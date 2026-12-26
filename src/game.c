/*
 * game.c - Delve: a hot-reloadable roguelike 2D mining platformer.
 *
 * One module, read top to bottom:
 *   1. base helpers (math, color, rng, noise)
 *   2. live config (Marshal schema: the single source of truth for tuning)
 *   3. game data (tiles, player, enemies, pickups, particles)
 *   4. world generation
 *   5. simulation (collision, player, tools, enemies, pickups)
 *   6. lighting (colored, smooth)
 *   7. art (procedural atlas) and rendering + HUD
 *   8. Marshal UI glue (context groups, hit test, direct manipulation, autosave)
 *   9. hot-reload entry points
 *
 * All game state lives in one GameState placed in host-owned memory, so it
 * survives hot reloads. Nothing in it points into this module.
 *
 * Units: positions and speeds are in tiles and tiles per second. Rendering
 * multiplies by TILE_PIXELS inside a raylib Camera2D.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MARSHAL_RAYLIB_UI_IMPLEMENTATION
#include "game_hot_api.h"
#include "raymath.h"
#include "rlgl.h"
#include "marshal_stream.h"
#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#else
#include <fcntl.h>      /* the saved run is a mapped file (section 9) */
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/* ============================================================================
 * 1. Base helpers
 * ============================================================================ */

#define WORLD_WIDTH   800
#define WORLD_HEIGHT  400
#define TILE_PIXELS   16.0f

#define ENEMY_MAX     96u
#define PICKUP_MAX    256u
#define PARTICLE_MAX  768u
#define PICKUP_SIZE   0.4f      /* tiles */
#define LIGHT_MAX_W   288
#define LIGHT_MAX_H   200
#define LIGHT_MARGIN  14

#define ARRAY_COUNT(array) ((int)(sizeof(array) / sizeof((array)[0])))
#define GAME_MAGIC    0x44454C03u   /* "DEL" + version: bump the last byte when a field changes meaning but not size */
#define CONFIG_FILE   "delve_config.marshal"
#if defined(DELVE_TEST_RUN)
#define SAVE_FILE     "gameplay_test.marshal"
#define SNAPSHOT_FILE "gameplay_test.snapshot.marshal"
#else
#define SAVE_FILE     "delve_echoes.marshal"
#define SNAPSHOT_FILE "delve_echoes.snapshot.marshal"   /* desktop: an atomic copy of the save, every save_interval */
#endif
#define SAVE_VERSION  4u            /* bump when a saved member changes meaning; older saves are then ignored */

static int32 clamp_int32(int32 value, int32 low, int32 high)
{
    if (value < low) return low;
    if (value > high) return high;
    return value;
}

static float approachf(float value, float target, float step)
{
    if (value < target) return (value + step > target) ? target : value + step;
    if (value > target) return (value - step < target) ? target : value - step;
    return value;
}

static float signf(float value)
{
    return (value < 0.0f) ? -1.0f : 1.0f;
}

static Vector2 vector2_make(float x, float y)
{
    Vector2 result;
    result.x = x;
    result.y = y;
    return result;
}

static Rectangle rectangle_make(float x, float y, float width, float height)
{
    Rectangle result;
    result.x = x;
    result.y = y;
    result.width = width;
    result.height = height;
    return result;
}

static Color color_make(int32 r, int32 g, int32 b, int32 a)
{
    Color result;
    result.r = (unsigned char)clamp_int32(r, 0, 255);
    result.g = (unsigned char)clamp_int32(g, 0, 255);
    result.b = (unsigned char)clamp_int32(b, 0, 255);
    result.a = (unsigned char)clamp_int32(a, 0, 255);
    return result;
}

/* Multiplies RGB by brightness, keeps alpha. */
static Color color_scale(Color color, float brightness)
{
    return color_make((int32)((float)color.r * brightness), (int32)((float)color.g * brightness),
                      (int32)((float)color.b * brightness), color.a);
}

static Color color_from_rgb(const float rgb[3])
{
    return color_make((int32)(mrui_clampf(rgb[0], 0.0f, 1.0f) * 255.0f), (int32)(mrui_clampf(rgb[1], 0.0f, 1.0f) * 255.0f),
                      (int32)(mrui_clampf(rgb[2], 0.0f, 1.0f) * 255.0f), 255);
}

static uint32 hash_uint32(uint32 x)
{
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

static uint32 hash_tile(int32 x, int32 y, uint32 seed)
{
    return hash_uint32((uint32)x * 374761393u + (uint32)y * 668265263u + seed * 2246822519u);
}

/* xorshift32; state must be non-zero */
static uint32 rng_next(uint32 *state)
{
    uint32 x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static float rng_float(uint32 *state)
{
    return (float)(rng_next(state) & 0xFFFFFFu) / 16777216.0f;
}

static float rng_range(uint32 *state, float low, float high)
{
    return low + (high - low) * rng_float(state);
}

/* Uniform integer in [0, count). count must be > 0. */
static uint32 rng_below(uint32 *state, uint32 count)
{
    return rng_next(state) % count;
}

static float noise_lattice(int32 x, int32 y, uint32 seed)
{
    return (float)(hash_tile(x, y, seed) & 0xFFFFFFu) / 16777215.0f;
}

/* Smooth value noise in [0, 1]. */
static float noise_value_2d(float x, float y, uint32 seed)
{
    float floor_x, floor_y, fraction_x, fraction_y, a, b, c, d, top, bottom;
    int32 cell_x, cell_y;
    floor_x = floorf(x);
    floor_y = floorf(y);
    cell_x = (int32)floor_x;
    cell_y = (int32)floor_y;
    fraction_x = x - floor_x;
    fraction_y = y - floor_y;
    fraction_x = fraction_x * fraction_x * (3.0f - 2.0f * fraction_x);
    fraction_y = fraction_y * fraction_y * (3.0f - 2.0f * fraction_y);
    a = noise_lattice(cell_x, cell_y, seed);
    b = noise_lattice(cell_x + 1, cell_y, seed);
    c = noise_lattice(cell_x, cell_y + 1, seed);
    d = noise_lattice(cell_x + 1, cell_y + 1, seed);
    top = a + (b - a) * fraction_x;
    bottom = c + (d - c) * fraction_x;
    return top + (bottom - top) * fraction_y;
}

/* Fractal sum of value noise, normalized back to [0, 1]. */
static float noise_fbm_2d(float x, float y, uint32 seed, uint32 octaves)
{
    float sum = 0.0f, amplitude = 0.5f, total = 0.0f, frequency = 1.0f;
    uint32 i;
    for (i = 0; i < octaves; i++)
    {
        sum += amplitude * noise_value_2d(x * frequency, y * frequency, seed + i * 1013u);
        total += amplitude;
        amplitude *= 0.5f;
        frequency *= 2.0f;
    }
    return sum / total;
}

/* ============================================================================
 * 2. Live config (Marshal)
 *
 * Every tunable lives in the Marshal handle. Each frame config_read unpacks
 * it into a transient GameConfig; nothing keeps a second copy across frames.
 * CONFIG_FIELDS is the one place a tunable's default, range and comment are
 * written; config_ensure_members adds missing ones, so older saves upgrade.
 * (Marshal local fixes this relies on: see README "Vendored Marshal".)
 * ============================================================================ */

typedef enum {
    DIFFICULTY_EASY,
    DIFFICULTY_NORMAL,
    DIFFICULTY_HARD,
    DIFFICULTY_COUNT
} Difficulty;

typedef struct {
    /* player */
    float move_speed;
    float jump_speed;
    float gravity;
    int32 max_health;
    float reach;
    float mine_speed;
    float player_color[3];
    /* world */
    int32 world_seed;
    float cave_density;
    float ore_density;
    float surface_roughness;
    float tree_density;
    /* enemies */
    uint8 difficulty;
    float enemy_spawn_rate;
    float enemy_speed;
    int32 enemy_cap;
    /* view */
    float light_radius;
    int32 lighting;
    float sky_color[3];
    float camera_zoom;
    int32 show_debug;
    float music_volume, sfx_volume;
    int32 mute;
    float save_interval;
    int32 predict_moves, smooth_guests, player_tags, show_chat;
} GameConfig;

typedef enum {
    CONFIG_REAL32,
    CONFIG_INT32,
    CONFIG_BOOLEAN,
    CONFIG_RGB
} ConfigKind;

typedef struct {
    const char *name;
    uint8       kind;
    size_t      offset;          /* into GameConfig */
    float       value[3];        /* default; scalars use value[0] */
    float       minimum, maximum;
    const char *comment;
} ConfigField;

#define CONFIG_AT(field) offsetof(GameConfig, field)

/* Read-only table: every tunable except the difficulty enum, in UI order. */
static const ConfigField CONFIG_FIELDS[] = {
    { "move_speed",        CONFIG_REAL32,  CONFIG_AT(move_speed),        { 9.0f },               2.0f,  24.0f, "Player run speed (tiles/s)" },
    { "jump_speed",        CONFIG_REAL32,  CONFIG_AT(jump_speed),        { 19.0f },              6.0f,  40.0f, "Jump speed (tiles/s); Alt+drag player" },
    { "gravity",           CONFIG_REAL32,  CONFIG_AT(gravity),           { 55.0f },             10.0f, 140.0f, "Gravity (tiles/s^2)" },
    { "max_health",        CONFIG_INT32,   CONFIG_AT(max_health),        { 10.0f },              3.0f,  30.0f, "Hearts at the start of a run" },
    { "reach",             CONFIG_REAL32,  CONFIG_AT(reach),             { 5.5f },               2.0f,  14.0f, "Mine / place / melee reach (tiles)" },
    { "mine_speed",        CONFIG_REAL32,  CONFIG_AT(mine_speed),        { 2.6f },               0.5f,  12.0f, "Pickaxe power per second" },
    { "player_color",      CONFIG_RGB,     CONFIG_AT(player_color),      { 0.96f, 0.74f, 0.36f }, 0.0f,   1.0f, "Player tunic color" },
    { "world_seed",        CONFIG_INT32,   CONFIG_AT(world_seed),        { 0.0f },               0.0f, 99999.0f, "0 = random each run; F5 regenerates" },
    { "cave_density",      CONFIG_REAL32,  CONFIG_AT(cave_density),      { 0.5f },               0.0f,   1.0f, "How hollow the underground is (F5)" },
    { "ore_density",       CONFIG_REAL32,  CONFIG_AT(ore_density),       { 0.5f },               0.0f,   1.0f, "Ore veins per area (F5)" },
    { "surface_roughness", CONFIG_REAL32,  CONFIG_AT(surface_roughness), { 0.5f },               0.0f,   1.0f, "Hill height (F5)" },
    { "tree_density",      CONFIG_REAL32,  CONFIG_AT(tree_density),      { 0.45f },              0.0f,   1.0f, "Trees on the surface (F5)" },
    { "enemy_spawn_rate",  CONFIG_REAL32,  CONFIG_AT(enemy_spawn_rate),  { 0.45f },              0.0f,   3.0f, "Spawn attempts per second" },
    { "enemy_speed",       CONFIG_REAL32,  CONFIG_AT(enemy_speed),       { 5.0f },               1.0f,  16.0f, "Enemy movement speed (tiles/s)" },
    { "enemy_cap",         CONFIG_INT32,   CONFIG_AT(enemy_cap),         { 14.0f },              0.0f,  80.0f, "Most enemies alive at once" },
    { "light_radius",      CONFIG_REAL32,  CONFIG_AT(light_radius),      { 9.0f },               2.0f,  30.0f, "Lantern radius (tiles); Alt+drag ring" },
    { "lighting",          CONFIG_BOOLEAN, CONFIG_AT(lighting),          { 1.0f },               0.0f,   1.0f, "Tile lighting (off = all lit)" },
    { "sky_color",         CONFIG_RGB,     CONFIG_AT(sky_color),         { 0.42f, 0.66f, 0.93f }, 0.0f,   1.0f, "Sky color" },
    { "camera_zoom",       CONFIG_REAL32,  CONFIG_AT(camera_zoom),       { 2.0f },               1.0f,   5.0f, "Camera zoom (mouse wheel)" },
    { "show_debug",        CONFIG_BOOLEAN, CONFIG_AT(show_debug),        { 0.0f },               0.0f,   1.0f, "Boxes, jump arc, light region" },
    { "predict_moves", CONFIG_BOOLEAN, CONFIG_AT(predict_moves), { 1 }, 0, 1, "Predict local movement while connected to a host" },
    { "smooth_guests", CONFIG_BOOLEAN, CONFIG_AT(smooth_guests), { 1 }, 0, 1, "Smooth what the host moves on a guest" },
    { "player_tags", CONFIG_BOOLEAN, CONFIG_AT(player_tags), { 1 }, 0, 1, "Show player numbers above other miners" },
    { "show_chat", CONFIG_BOOLEAN, CONFIG_AT(show_chat), { 1 }, 0, 1, "Show what players say" },
    { "music_volume",      CONFIG_REAL32,  CONFIG_AT(music_volume),      { 0.63f },              0.0f,   1.0f, "Score volume" },
    { "sfx_volume",        CONFIG_REAL32,  CONFIG_AT(sfx_volume),        { 0.78f },              0.0f,   1.0f, "Sound effect volume" },
    { "mute",              CONFIG_BOOLEAN, CONFIG_AT(mute),              { 0.0f },               0.0f,   1.0f, "Mute both channels (V)" },
    { "save_interval",     CONFIG_REAL32,  CONFIG_AT(save_interval),     { 1.0f },               0.1f,  30.0f, "Seconds between snapshots (desktop) or saves (browsers) of the run" },
};
#define CONFIG_FIELD_COUNT (sizeof(CONFIG_FIELDS) / sizeof(CONFIG_FIELDS[0]))

static const ConfigField *config_field_find(const char *name)
{
    uint32 i;
    for (i = 0; i < CONFIG_FIELD_COUNT; i++)
    {
        if (strcmp(CONFIG_FIELDS[i].name, name) == 0) return &CONFIG_FIELDS[i];
    }
    return NULL;
}

/* Writes a real32 tunable clamped to its default range, so direct-manipulation
   handles stay inside the same bounds as the schema. */
static float config_real32_set_clamped(MarshalHandleHeader *h, const char *name, float value)
{
    const ConfigField *field = config_field_find(name);
    value = mrui_clampf(value, field->minimum, field->maximum);
    marshal_real32_root_set(h, (char *)name, value);
    return value;
}

static void config_ensure_members(MarshalHandleHeader *h)
{
    MarshalAccessReturnCode error;
    uint32 i;

    for (i = 0; i < CONFIG_FIELD_COUNT; i++)
    {
        const ConfigField *field = &CONFIG_FIELDS[i];
        char *name = (char *)field->name, *comment = (char *)field->comment;
        switch (field->kind)
        {
            case CONFIG_REAL32:
            {
                float value = field->value[0], range[2];
                marshal_real32_root_get(h, name, value, &error);
                if (error != MARSHAL_ARC_ERROR_NO_SUCH_STRUCT_MEMBER) break;
                range[0] = field->minimum;
                range[1] = field->maximum;
                marshal_real32_root_set_create_detailed(h, name, value, MARSHAL_MEMBER_UNIT_NONE, comment, range, &value);
            } break;

            case CONFIG_INT32:
            {
                int32 value = (int32)field->value[0], range[2];
                marshal_int32_root_get(h, name, value, &error);
                if (error != MARSHAL_ARC_ERROR_NO_SUCH_STRUCT_MEMBER) break;
                range[0] = (int32)field->minimum;
                range[1] = (int32)field->maximum;
                marshal_int32_root_set_create_detailed(h, name, value, MARSHAL_MEMBER_UNIT_NONE, comment, range, &value);
            } break;

            case CONFIG_BOOLEAN:
            {
                boolean value = (boolean)(field->value[0] != 0.0f);
                marshal_boolean_root_get(h, name, value, &error);
                if (error != MARSHAL_ARC_ERROR_NO_SUCH_STRUCT_MEMBER) break;
                marshal_boolean_root_set_create_detailed(h, name, value, MARSHAL_MEMBER_UNIT_NONE, comment, &value);
            } break;

            case CONFIG_RGB:
            {
                float probe[3], rgb[3], range[2];
                if (marshal_real32_root_vector_get(h, name, probe, 3) != MARSHAL_ARC_ERROR_NO_SUCH_STRUCT_MEMBER) break;
                rgb[0] = field->value[0];
                rgb[1] = field->value[1];
                rgb[2] = field->value[2];
                range[0] = field->minimum;
                range[1] = field->maximum;
                marshal_real32_root_vector_set_create_detailed(h, name, rgb, 3, MARSHAL_MEMBER_UNIT_NONE, comment, range, rgb);
            } break;
        }
    }

    marshal_enum_slot_root_get(h, "difficulty", &error);
    if (error == MARSHAL_ARC_ERROR_NO_SUCH_STRUCT_MEMBER)
    {
        /* explicit values: ordered enums (values == NULL) break marshal_print */
        char *names[3];
        uint8 values[3];
        MarshalTypeID type;
        names[0] = "Easy";
        names[1] = "Normal";
        names[2] = "Hard";
        values[0] = DIFFICULTY_EASY;
        values[1] = DIFFICULTY_NORMAL;
        values[2] = DIFFICULTY_HARD;
        type = marshal_enum_allocate(h, "Difficulty", 3, names, values, MARSHAL_TYPE_UINT8);
        marshal_enum_slot_root_set_create_detailed(h, "difficulty", DIFFICULTY_NORMAL, type, MARSHAL_MEMBER_UNIT_NONE,
                                                   "Enemy damage, health, spawns", DIFFICULTY_NORMAL);
    }
}

static MarshalHandleHeader *config_create_default(void)
{
    MarshalHandleHeader *h = marshal_handle_create_root(8192, "DelveConfig", MARSHAL_STRUCT_UNIT_NONE,
                                                        "Delve roguelike platformer tuning");
    config_ensure_members(h);
    return h;
}

static GameConfig config_read(MarshalHandleHeader *h)
{
    GameConfig config;
    MarshalAccessReturnCode error;
    uint32 i;

    for (i = 0; i < CONFIG_FIELD_COUNT; i++)
    {
        const ConfigField *field = &CONFIG_FIELDS[i];
        char *name = (char *)field->name;
        void *slot = (char *)&config + field->offset;
        switch (field->kind)
        {
            case CONFIG_REAL32:  *(float *)slot = marshal_real32_root_get(h, name, field->value[0], &error); break;
            case CONFIG_INT32:   *(int32 *)slot = marshal_int32_root_get(h, name, (int32)field->value[0], &error); break;
            case CONFIG_BOOLEAN: *(int32 *)slot = !!marshal_boolean_root_get(h, name, (boolean)(field->value[0] != 0.0f), &error); break;
            case CONFIG_RGB:
            {
                float *rgb = (float *)slot;
                rgb[0] = field->value[0];
                rgb[1] = field->value[1];
                rgb[2] = field->value[2];
                marshal_real32_root_vector_get(h, name, rgb, 3);
            } break;
        }
    }
    config.difficulty = marshal_enum_slot_root_get(h, "difficulty", &error);
    if (error != MARSHAL_ARC_SUCCESS || config.difficulty >= DIFFICULTY_COUNT) config.difficulty = DIFFICULTY_NORMAL;

    /* Safety only: the UI lets ranges be edited live, so guard what the
       simulation divides by, sizes arrays with, or would break at zero. */
    if (config.max_health < 1) config.max_health = 1;
    if (config.gravity < 1.0f) config.gravity = 1.0f;
    if (config.mine_speed < 0.05f) config.mine_speed = 0.05f;
    if (config.light_radius < 1.0f) config.light_radius = 1.0f;
    if (config.camera_zoom < 0.25f) config.camera_zoom = 0.25f;
    if (config.enemy_cap < 0) config.enemy_cap = 0;
    if (config.enemy_cap > (int32)ENEMY_MAX) config.enemy_cap = (int32)ENEMY_MAX;
    return config;
}

/* Per-difficulty multipliers: one row per Difficulty. */
static const float DIFFICULTY_SPAWN_SCALE[DIFFICULTY_COUNT]  = { 0.6f, 1.0f, 1.5f };
static const float DIFFICULTY_HEALTH_SCALE[DIFFICULTY_COUNT] = { 0.75f, 1.0f, 1.4f };
static const int32 DIFFICULTY_DAMAGE[DIFFICULTY_COUNT]       = { 1, 1, 2 };

#include "sound.h"

/* ============================================================================
 * 3. Game data
 * ============================================================================ */

typedef enum {
    TK_AIR,
    TK_DIRT,
    TK_GRASS,
    TK_STONE,
    TK_TRUNK,
    TK_LEAVES,
    TK_PLANK,
    TK_COPPER,
    TK_IRON,
    TK_GOLD,
    TK_CRYSTAL,
    TK_TORCH,
    TK_BEDROCK,
    TK_PORTAL,
    TK_CACHE,
    TK_HEART,       /* never a tile: a heart on the ground */
    TK_ALTAR,       /* offers a relic */
    TK_TABLET,      /* a carved stone */
    TK_COUNT
} TileKind;

/* Items are the tile kinds up to the heart. The inventory in every save has this
   many places, so tiles that nobody can carry come after them. */
#define ITEM_HEART  TK_HEART
#define ITEM_COUNT  (TK_HEART + 1)

typedef struct {
    const char *name;
    Color       color;
    uint8       solid;
    float       hardness;   /* seconds of mining at power 1; 0 = cannot be mined */
    float       emission;   /* light it gives off, 0..1 */
    Color       glow;       /* color of that light */
    uint8       drop;       /* item it becomes when mined (TK_AIR = nothing) */
    uint32      value;      /* gold when picked up */
} TileInfo;

/* Read-only table, one row per TileKind, in enum order. */
static const TileInfo TILE_INFO[TK_COUNT] = {
    { "Air",     {   0,   0,   0,   0 }, 0, 0.00f, 0.00f, {   0,   0,   0,   0 }, TK_AIR,     0 },
    { "Dirt",    { 136,  96,  66, 255 }, 1, 0.45f, 0.00f, {   0,   0,   0,   0 }, TK_DIRT,    0 },
    { "Grass",   {  92, 164,  70, 255 }, 1, 0.50f, 0.00f, {   0,   0,   0,   0 }, TK_DIRT,    0 },
    { "Stone",   { 118, 118, 130, 255 }, 1, 1.30f, 0.00f, {   0,   0,   0,   0 }, TK_STONE,   0 },
    { "Trunk",   { 122,  84,  52, 255 }, 0, 0.70f, 0.00f, {   0,   0,   0,   0 }, TK_PLANK,   0 },
    { "Leaves",  {  58, 132,  62, 235 }, 0, 0.15f, 0.00f, {   0,   0,   0,   0 }, TK_AIR,     0 },
    { "Plank",   { 176, 128,  76, 255 }, 1, 0.60f, 0.00f, {   0,   0,   0,   0 }, TK_PLANK,   0 },
    { "Copper",  { 212, 124,  70, 255 }, 1, 1.70f, 0.00f, {   0,   0,   0,   0 }, TK_COPPER,  2 },
    { "Iron",    { 206, 196, 186, 255 }, 1, 2.30f, 0.00f, {   0,   0,   0,   0 }, TK_IRON,    5 },
    { "Gold",    { 246, 206,  64, 255 }, 1, 2.90f, 0.00f, {   0,   0,   0,   0 }, TK_GOLD,   12 },
    { "Crystal", { 226,  92, 226, 255 }, 1, 2.00f, 0.60f, { 214, 110, 255, 255 }, TK_CRYSTAL,25 },
    { "Torch",   { 255, 196,  92, 255 }, 0, 0.05f, 1.00f, { 255, 178, 100, 255 }, TK_TORCH,   0 },
    { "Bedrock", {  38,  34,  44, 255 }, 1, 0.00f, 0.00f, {   0,   0,   0,   0 }, TK_AIR,     0 },
    { "Portal",  { 168,  92, 255, 255 }, 0, 0.00f, 0.95f, { 170, 100, 255, 255 }, TK_AIR,     0 },
    { "Sun chest",{ 255, 188, 58, 255 }, 0, 0.45f, 0.92f, { 255, 185,  76, 255 }, TK_AIR,     0 },
    { "Heart",   { 232,  52,  72, 255 }, 0, 0.00f, 0.00f, {   0,   0,   0,   0 }, TK_AIR,     0 },
    { "Altar",   { 120, 255, 214, 255 }, 0, 1.60f, 0.55f, { 120, 235, 214, 255 }, TK_AIR,     0 },
    { "Tablet",  { 150, 196, 214, 255 }, 0, 0.00f, 0.22f, { 110, 170, 220, 255 }, TK_AIR,     0 },
};

#define HOTBAR_COUNT 4u
static const uint8 HOTBAR_ITEMS[HOTBAR_COUNT] = { TK_TORCH, TK_DIRT, TK_STONE, TK_PLANK };

/* Atlas layout: one row per tile kind plus two cave-wall rows and a decoration
   row; 32 columns = 2 variants x 16 edge masks. Cells are 18 px: a 16 px tile
   with its border pixels repeated, so filtering never pulls in a neighbor. */
enum {
    ART_ROW_WALL_DIRT = TK_COUNT,
    ART_ROW_WALL_STONE,
    ART_ROW_DECOR,
    ART_ROW_COUNT
};
#define ATLAS_CELL     18
#define ATLAS_COLUMNS  32
#define ATLAS_WIDTH    (ATLAS_COLUMNS * ATLAS_CELL)
#define ATLAS_HEIGHT   (ART_ROW_COUNT * ATLAS_CELL)

/* edge mask bits: which sides of a solid tile face open air */
#define EDGE_TOP     1u
#define EDGE_RIGHT   2u
#define EDGE_BOTTOM  4u
#define EDGE_LEFT    8u

/* decoration cells in ART_ROW_DECOR */
enum {
    DECOR_TUFT = 0,          /* 4 grass tufts */
    DECOR_FLOWER = 4,        /* red, yellow, blue */
    DECOR_MUSHROOM = 7,      /* cyan, pink: both glow */
    DECOR_PEBBLE = 9,
    DECOR_STALACTITE = 11,
    DECOR_COUNT = 13
};

/* particle flags */
#define PF_GLOW     1u       /* drawn additively, shines in the dark */
#define PF_PUFF     2u       /* soft round dust */
#define PF_WANDER   4u       /* drifts and blinks (fireflies) */
#define PF_FLOAT    8u       /* no gravity */

#define SCARF_POINTS 5u

typedef enum {
    EK_SLIME,
    EK_BAT,
    EK_WISP,
    EK_WARDEN,
    EK_BUG,         /* a heisenbug: drifts through rock, but not while somebody looks at it */
    EK_POINTER,     /* a stray pointer: runs away with gold */
    EK_COUNT
} EnemyKind;

typedef struct {
    float width, height;     /* tiles */
    int32 base_health;
    Color color;
} EnemyInfo;

/* Read-only table, one row per EnemyKind, in enum order. */
static const EnemyInfo ENEMY_INFO[EK_COUNT] = {
    { 1.0f, 0.75f, 6, {  80, 200, 110, 220 } },    /* EK_SLIME */
    { 0.8f, 0.60f, 4, { 130,  90, 160, 255 } },    /* EK_BAT */
    { 0.9f, 0.90f, 7, { 255, 115, 68, 255 } },      /* EK_WISP */
    { 2.4f, 2.6f, 76, { 175, 103, 255, 255 } },     /* EK_WARDEN */
    { 0.9f, 0.90f, 6, { 116, 240, 226, 255 } },     /* EK_BUG */
    { 0.7f, 0.70f, 9, { 255, 214, 84, 255 } },      /* EK_POINTER */
};

/* Enemy, Pickup and Player live inside the save's Marshal handle (section 9),
   which packs struct members back to back. Their fields are ordered and padded
   so the C layout has no hidden padding, and save_bind checks every offset. */
typedef struct {
    float x, y;              /* top-left, tiles */
    float vx, vy;
    float width, height;
    int32 health;
    float hop_timer;
    float hurt_timer;
    float phase;
    uint8 kind;
    uint8 on_ground;
    uint8 reserved[2];
} Enemy;

typedef struct {
    float x, y;
    float vx, vy;
    float age;
    uint8 item;
    uint8 reserved[3];
} Pickup;

typedef struct {
    float x, y;
    float vx, vy;
    float life, life_max;
    float size;
    float phase;
    uint32 flags;            /* PF_* */
    Color color;
} Particle;

typedef struct {
    float x, y;              /* top-left, tiles */
    float vx, vy;
    float width, height;
    int32 health;
    float invulnerable_timer;
    float attack_cooldown;
    float swing_timer;
    float swing_angle;
    float coyote_timer;
    float jump_buffer_timer;
    float squash;            /* >0 squashed (landing), <0 stretched (jumping) */
    float walk_phase;
    uint8 on_ground;
    uint8 facing_left;
    uint8 reserved[2];
} Player;

typedef enum {
    GM_PLAYING,
    GM_DEAD
} GameMode;

typedef enum {
    DM_NONE,
    DM_LIGHT_RADIUS,
    DM_JUMP_APEX
} DragMode;

enum { BLADE, BOW, PRISM, WEAPON_COUNT };
static const char *const WEAPON_NAMES[] = { "Dawnblade", "Longbow", "Prism rod" };
enum { DRILL, EDGE, TWIN, ROD, WINGS, TONIC, TORCHES, RECIPE_COUNT };
#define GEAR(i) (1u << (i))

typedef struct {
    Vector2 at, velocity;
    float life;
    int32 damage;
    uint8 kind;
} Bolt;
#define HOSTILE 3u
#define HOSTILE_RANGE (7*3.2f)   /* tiles: a wisp's bolt speed times its life */

/* Everything about the run that is not an array: lives in the save handle. */
typedef struct {
    uint64 checksum;                 /* snapshots only: snapshot_checksum of the file with this field zero */
    uint64 boot_hash;                /* hash of the boot id when this run was last opened (desktop) */
    uint32 rng_state;
    uint32 run_seed;
    uint32 floor;
    uint32 gold;
    uint32 kills;
    uint32 best_score;
    uint32 hotbar_index;
    uint32 enemy_count;
    uint32 pickup_count;
    uint32 inventory[ITEM_COUNT];
    int32  portal_x, portal_y;       /* top-left tile of the 2x3 portal */
    int32  mine_x, mine_y;
    float  run_time;
    float  spawn_timer;
    float  portal_flash;
    float  mine_progress;
    uint8  mode;
    uint8  show_help;
    uint8  touch_place;              /* touch "place" toggle: touches in the world place blocks instead of mining */
    uint8  clean_exit;               /* set as the game closes, after everything is on disk; cleared on open */
    uint8  frame_open;               /* set while a frame changes the run; a crash that leaves it set left the frame half applied */
    uint8  reserved[3];              /* [RESERVED_FORM] is how the floor was made (depths.h); the rest pads */
    uint32 level;
    uint32 xp;
    uint32 seals;
    uint32 weapon;
    uint32 gear;                     /* GEAR() from the forge, RELIC() from altars */
    uint32 tonics;
    uint32 wardens;
} RunState;

/* The host's player stays in the original Marshal save. Guests are transient.
   All players draw from the same inventory, but work independently. */
typedef struct {
    int32 x, y;
    float progress;
    uint32 slot;
} Tool;

#include "motion.h"
#define DELVE_PLAYERS 1025u         /* slot 0 is the native host; browsers use the rest. LAN stops at MS_SLOTS */
#include "talk.h"
#include "multiplayer.h"

#define SAVE_BUFFER_BYTES  (768u * 1024u)

typedef struct {
    uint32   magic;
    uint32   layout_size;        /* sizeof(GameState) when initialized: a layout change forces a fresh game */
    uint32   cosmetic_rng;
    int      predicting;
    Multiplayer net;
    const MarshalHandleHeader *ensured_config;   /* config handle and reload that config_ensure_members last ran for */
    int32    ensured_reload;

    /* The run: pointers into save_bytes, a serialized Marshal handle the game
       works on in place. On desktop that memory is the save file itself. */
    RunState *run;
    Player   *player;
    Enemy    *enemies;                         /* [ENEMY_MAX], run->enemy_count used */
    Pickup   *pickups;                         /* [PICKUP_MAX], run->pickup_count used */
    int32    *surface_y;                       /* [WORLD_WIDTH] generated surface row: tiles below it have a cave backwall */
    uint8   (*tiles)[WORLD_WIDTH];             /* [WORLD_HEIGHT] */
    uint8   (*explored)[WORLD_WIDTH];          /* [WORLD_HEIGHT] seen by the player this floor: the minimap's fog of war */
    uint8   *save_bytes;                       /* the save: SAVE_FILE mapped into memory (desktop), or save_buffer (browsers) */
    uint64   save_size;
    MarshalHandleHeader save_view;             /* static Marshal handle over save_bytes, for reading the schema */
    uint64   save_buffer[SAVE_BUFFER_BYTES / 8u];   /* lays out new saves; the save itself in browsers. uint64: 8-aligned */

    uint8    drag_mode;
    float    save_timer;         /* config autosave */
    float    game_save_timer;
    float    save_milliseconds;  /* cost of the last save, shown with show_debug */
    uint8    touch_mode;         /* a touch screen was used: show on-screen controls */
    uint32   touch_held;         /* TB_* buttons held last frame */
    uint8    touch_held_world;   /* a touch on the world was held last frame */
    float    flick_time;         /* left for a second push of the MOVE stick, which dashes */
    int8     flick_side, stick_side;    /* of the first push; where the stick is pushed now */

    Camera2D camera;

    uint32   particle_count;
    Particle particles[PARTICLE_MAX];


    int32    light_x0, light_y0;               /* light map covers [x0, x0+w) x [y0, y0+h) */
    int32    light_width, light_height;
    float    light[LIGHT_MAX_H][LIGHT_MAX_W][3];      /* RGB */
    float    light_decay[LIGHT_MAX_H][LIGHT_MAX_W];   /* falloff per tile this frame: faster through solids */

    /* effects */
    float    shake;                                    /* screen shake strength, decays */
    float    hurt_flash;
    float    ambient_timer;
    Vector2  scarf[SCARF_POINTS];                      /* tiles; [0] is tied to the neck */

    Soundscape sound;
    Bolt bolts[128];
    uint32 bolt_count;
    float dash_time, dash_cooldown;
    uint8 jumped;
    float slash_time;
    float impact_time;
    uint32 chain;                /* kills in a row, the party's together */
    float chain_time;            /* left for the next one */
    Vector2 blasts[32];          /* where the Arena stone's work waits for the next tick */
    uint32 blast_count;
    uint8 title, forge_open, show_map, wait_release;
    int32 recipe;
    char notice[96];
    float notice_time;
    /* What the HUD last saw, so it can report changes. Not saved. */
    uint32 last_mode, seen_floor, previous_best, forge_told;
    uint32 seen_items[ITEM_COUNT];
    uint32 seen_gear, seen_chain, seen_seals, seen_level;
    float chain_left;            /* what the meter over the miner shows */
    uint64 found;                /* the miner's log, one bit per discovery: kept between runs (logbook.h) */
    uint8 log_read, hollow_heard;
    uint32 slain;                /* 1 << EnemyKind of what fell since the log looked */
    float idle_time;
    float mode_time, floor_time;
    struct { uint8 item; uint32 count; float time; } gains[4];

    Talk talk;                   /* the host's own, or a copy of it */
    uint32 heard;                /* its serial when talk_update last looked */
    float line_left[TALK_LINES]; /* seconds a line still shows */
    uint32 line_who[TALK_LINES]; /* the guest id that said it: slots are used again */
    uint8 talk_open, talk_released;              /* TALK_* being typed; the key that opened it is up again */
    char talk_text[SAY_MAX + 1u];
    TalkSent sent[TALK_SENT];    /* own texts, until they come back */
    uint32 sent_count, unshown;  /* and how many never did */
    uint32 signs_saved;          /* signs_serial of what is on disk */

    /* GPU art: baked by art_bake, again after every hot reload so art edits show live */
    uint8     art_ready;
    int32     art_reload;
    float     minimap_timer;
    Texture2D atlas, glow_texture, cloud_texture, vignette_texture, light_texture, minimap_texture;
    Color     art_pixels[ATLAS_WIDTH * ATLAS_HEIGHT];  /* CPU scratch for baking */
    Color     light_pixels[LIGHT_MAX_W * LIGHT_MAX_H];
    Color     minimap_pixels[WORLD_WIDTH * WORLD_HEIGHT];
    int32     stick_enemy;       /* live index, never serialized; -1 when not targeting */
    uint32    stick_weapon;      /* actual attack, including the automatic bow */
    Vector2   combat_direction;
    float     mine_delay;        /* don't break the floor just as a target dies */
} GameState;

/* Compile-time check: GameState must fit in the block the host allocates. */
typedef char game_state_fits_in_game_memory[(sizeof(GameState) <= GAME_MEMORY_SIZE) ? 1 : -1];

static int network_active(const GameState *game)
{
    return game->net.stream != NULL || game->net.dedicated != 0;
}

/* ============================================================================
 * 4. World generation
 * ============================================================================ */

static uint8 world_tile_get(const GameState *game, int32 x, int32 y)
{
    if (x < 0 || y < 0 || x >= WORLD_WIDTH || y >= WORLD_HEIGHT) return TK_BEDROCK;
    return game->tiles[y][x];
}

static void world_tile_set(GameState *game, int32 x, int32 y, uint8 kind)
{
    if (x < 0 || y < 0 || x >= WORLD_WIDTH || y >= WORLD_HEIGHT) return;
    game->tiles[y][x] = kind;
}

/* Above the world (y < 0) is open sky; the sides and bottom are walls. */
static int world_tile_is_solid(const GameState *game, int32 x, int32 y)
{
    if (y < 0 && x >= 0 && x < WORLD_WIDTH) return 0;
    return TILE_INFO[world_tile_get(game, x, y)].solid;
}

static void world_circle_carve(GameState *game, float center_x, float center_y, float radius)
{
    int32 x, y, x0, x1, y0, y1;
    float dx, dy;
    x0 = (int32)floorf(center_x - radius);
    x1 = (int32)ceilf(center_x + radius);
    y0 = (int32)floorf(center_y - radius);
    y1 = (int32)ceilf(center_y + radius);
    for (y = y0; y <= y1; y++)
    {
        for (x = x0; x <= x1; x++)
        {
            dx = (float)x + 0.5f - center_x;
            dy = (float)y + 0.5f - center_y;
            if (dx * dx + dy * dy > radius * radius) continue;
            if (world_tile_get(game, x, y) == TK_BEDROCK) continue;
            world_tile_set(game, x, y, TK_AIR);
        }
    }
}

#include "depths.h"
#include "logbook.h"

static void world_generate(GameState *game, const GameConfig *config)
{
    uint32 seed, rng, i, count, steps, step;
    int32 x, y, surface, dirt_depth, height, length;
    float depth_t, blob, ridge, n, hills, walk_x, walk_y, angle, radius, roll;
    uint8 ore;

    seed = hash_uint32(game->run->run_seed * 7919u + game->run->floor * 104729u + 1u);
    rng = seed | 1u;
    game->run->reserved[RESERVED_FORM] = FLOOR_FORM;

    /* 1. Surface height per column: broad hills plus small bumps. */
    for (x = 0; x < WORLD_WIDTH; x++)
    {
        n = noise_fbm_2d((float)x * 0.012f, 0.5f, seed, 4u) - 0.5f;
        hills = noise_fbm_2d((float)x * 0.06f, 7.5f, seed + 1u, 2u) - 0.5f;
        surface = 80 + (int32)(n * (24.0f + config->surface_roughness * 130.0f) + hills * config->surface_roughness * 14.0f);
        game->surface_y[x] = clamp_int32(surface, 30, 150);
    }

    /* A first-run lesson in both directions: clear shot left, sun chest right. */
    int entrance_left = WORLD_WIDTH/2 - (game->run->floor == 1 ? 8 : 4);
    for (x = entrance_left; x <= WORLD_WIDTH/2 + 4; x++)
        game->surface_y[x] = game->surface_y[WORLD_WIDTH/2];

    /* 2. Layers: air, grass, dirt, stone. */
    for (x = 0; x < WORLD_WIDTH; x++)
    {
        surface = game->surface_y[x];
        dirt_depth = 4 + (int32)(noise_value_2d((float)x * 0.11f, 3.0f, seed + 2u) * 7.0f);
        for (y = 0; y < WORLD_HEIGHT; y++)
        {
            if (y < surface) game->tiles[y][x] = TK_AIR;
            else if (y == surface) game->tiles[y][x] = TK_GRASS;
            else if (y < surface + dirt_depth) game->tiles[y][x] = TK_DIRT;
            else game->tiles[y][x] = TK_STONE;
        }
    }

    /* 3. Caves: open blobs plus thin ridge tunnels, both a bit more open with depth. */
    for (y = 0; y < WORLD_HEIGHT; y++)
    {
        for (x = 0; x < WORLD_WIDTH; x++)
        {
            surface = game->surface_y[x];
            if (y <= surface + 5) continue;
            depth_t = (float)(y - surface) / (float)(WORLD_HEIGHT - surface);
            blob = noise_fbm_2d((float)x * 0.045f, (float)y * 0.06f, seed + 3u, 4u);
            if (blob > 0.66f - config->cave_density * 0.14f - depth_t * 0.05f)
            {
                game->tiles[y][x] = TK_AIR;
                continue;
            }
            ridge = fabsf(noise_fbm_2d((float)x * 0.022f, (float)y * 0.034f, seed + 4u, 3u) - 0.5f);
            if (ridge < 0.008f + config->cave_density * 0.022f) game->tiles[y][x] = TK_AIR;
        }
    }

    /* 4. Worm tunnels; the first few start on the surface so there are ways in. */
    count = 10u + (uint32)(config->cave_density * 30.0f);
    for (i = 0; i < count; i++)
    {
        walk_x = rng_range(&rng, 10.0f, (float)WORLD_WIDTH - 10.0f);
        if (i < 4u) walk_y = (float)game->surface_y[(int32)walk_x] - 1.0f;
        else walk_y = rng_range(&rng, (float)game->surface_y[(int32)walk_x] + 10.0f, (float)WORLD_HEIGHT - 10.0f);
        angle = (i < 4u) ? rng_range(&rng, 0.6f, 2.5f) : rng_range(&rng, 0.0f, 2.0f * PI);
        steps = 80u + rng_below(&rng, 200u);
        for (step = 0; step < steps; step++)
        {
            radius = 1.1f + 1.4f * noise_value_2d((float)step * 0.05f, (float)i, seed + 5u);
            world_circle_carve(game, walk_x, walk_y, radius);
            walk_x += cosf(angle);
            walk_y += sinf(angle) * 0.75f;
            angle += rng_range(&rng, -0.35f, 0.35f);
            if (i < 4u && step < 30u) angle = mrui_clampf(angle, 0.5f, 2.6f);    /* keep entrances heading down */
        }
    }

    /* 5. Ore veins: richer ores deeper down. */
    count = (uint32)((float)(WORLD_WIDTH * WORLD_HEIGHT) / 240.0f * config->ore_density *
                     (floor_twist(game->run) == TWIST_RICH ? 2.0f : 1.0f));
    for (i = 0; i < count; i++)
    {
        x = (int32)rng_below(&rng, WORLD_WIDTH);
        y = (int32)rng_below(&rng, WORLD_HEIGHT);
        if (game->tiles[y][x] != TK_STONE) continue;
        depth_t = (float)(y - game->surface_y[x]) / (float)(WORLD_HEIGHT - game->surface_y[x]);
        roll = rng_float(&rng);
        if (depth_t > 0.55f && roll < 0.08f) ore = TK_CRYSTAL;
        else if (depth_t > 0.45f && roll < 0.35f) ore = TK_GOLD;
        else if (depth_t > 0.2f && roll < 0.6f) ore = TK_IRON;
        else ore = TK_COPPER;
        length = (ore == TK_CRYSTAL) ? 2 + (int32)rng_below(&rng, 3u) : 3 + (int32)rng_below(&rng, 7u);
        for (; length > 0; length--)
        {
            if (world_tile_get(game, x, y) == TK_STONE) game->tiles[y][x] = ore;
            x += (int32)rng_below(&rng, 3u) - 1;
            y += (int32)rng_below(&rng, 3u) - 1;
        }
    }

    /* 6. Trees on flat grass. */
    for (x = 4; x < WORLD_WIDTH - 4; x++)
    {
        surface = game->surface_y[x];
        if (abs(x - WORLD_WIDTH/2) < 6) continue;
        if (rng_float(&rng) > config->tree_density * 0.14f) continue;
        if (game->tiles[surface][x] != TK_GRASS) continue;
        if (game->surface_y[x - 1] != surface || game->surface_y[x + 1] != surface) continue;
        height = 4 + (int32)rng_below(&rng, 6u);
        for (y = surface - 1; y >= surface - height; y--) world_tile_set(game, x, y, TK_TRUNK);
        for (y = surface - height - 2; y <= surface - height + 1; y++)
        {
            int32 leaf_x;
            for (leaf_x = x - 2; leaf_x <= x + 2; leaf_x++)
            {
                if (abs(leaf_x - x) == 2 && (y == surface - height - 2 || y == surface - height + 1)) continue;
                if (world_tile_get(game, leaf_x, y) == TK_AIR) world_tile_set(game, leaf_x, y, TK_LEAVES);
            }
        }
        x += 4;
    }

    /* 7. Bedrock frame. */
    for (y = 0; y < WORLD_HEIGHT; y++)
    {
        for (x = 0; x < WORLD_WIDTH; x++)
        {
            if (y >= WORLD_HEIGHT - 2 || x < 2 || x >= WORLD_WIDTH - 2) game->tiles[y][x] = TK_BEDROCK;
        }
    }

    /* 8. Exit portal in a chamber near the bottom. */
    game->run->portal_x = 40 + (int32)rng_below(&rng, WORLD_WIDTH - 80);
    game->run->portal_y = WORLD_HEIGHT - 14 - (int32)rng_below(&rng, 18u);
    for (y = game->run->portal_y - 3; y <= game->run->portal_y + 2; y++)
    {
        for (x = game->run->portal_x - 3; x <= game->run->portal_x + 4; x++) world_tile_set(game, x, y, TK_AIR);
    }
    for (x = game->run->portal_x - 3; x <= game->run->portal_x + 4; x++) world_tile_set(game, x, game->run->portal_y + 3, TK_STONE);
    for (y = game->run->portal_y; y < game->run->portal_y + 3; y++)
    {
        world_tile_set(game, game->run->portal_x, y, TK_PORTAL);
        world_tile_set(game, game->run->portal_x + 1, y, TK_PORTAL);
    }

    /* 9. Clear the spawn point of trees. Tunnels can cut through the level
       ground we made earlier; keep a short, mineable roof over them here. */
    for (x = entrance_left; x <= WORLD_WIDTH / 2 + 3; x++)
    {
        surface = game->surface_y[x];
        for (y = 0; y < surface; y++) world_tile_set(game, x, y, TK_AIR);
        for (y = surface; y < surface + 3; y++)
            if (world_tile_get(game,x,y) == TK_AIR)
                world_tile_set(game,x,y,y == surface ? TK_GRASS : TK_DIRT);
    }
    /* 10. A short set of waypoints into the dark, independent of cave density. */
    for (i = 0; i < 3; i++)
    {
        Vector2 site = shrine(game, i);
        int32 cx = (int32)site.x, cy = (int32)site.y;
        int32 width = i == 2 ? 13 : 6, roof = i == 2 ? 9 : 5;
        if (i > 0)
        {
            for (x = cx-width; x <= cx+width; x++)
            {
                for (y = cy-roof; y <= cy; y++) world_tile_set(game, x, y, TK_AIR);
                world_tile_set(game, x, cy+1, TK_PLANK);
                if (abs(x-cx) == width-1)
                {
                    for (y = cy-roof; y <= cy; y++) world_tile_set(game, x, y, TK_TRUNK);
                    world_tile_set(game, x, cy-2, TK_TORCH);
                }
                if (abs(x-cx) <= 2) world_tile_set(game, x, cy+2, i == 1 ? TK_IRON : TK_CRYSTAL);
                if (i == 2 && abs(x-cx) >= 5 && abs(x-cx) <= 8) world_tile_set(game, x, cy-3, TK_PLANK);
            }
        }
        world_tile_set(game, cx, cy, TK_CACHE);
    }
    depths_build(game);
}

/* ============================================================================
 * 5. Simulation
 * ============================================================================ */

static int world_box_overlaps_solid(const GameState *game, float x, float y, float width, float height)
{
    return tiles_box_overlaps(game->tiles, x, y, width, height);
}

static int point_in_box(float px, float py, float x, float y, float width, float height)
{
    return px >= x && px <= x + width && py >= y && py <= y + height;
}

static int box_overlaps_box(float ax, float ay, float aw, float ah, float bx, float by, float bw, float bh)
{
    return ax < bx + bw && bx < ax + aw && ay < by + bh && by < ay + ah;
}

static uint32 world_box_move(const GameState *game, float *x, float *y, float width, float height, float dx, float dy)
{
    return tiles_box_move(game->tiles, x, y, width, height, dx, dy);
}

static void particle_emit(GameState *game, float x, float y, float vx, float vy, float life, float size, Color color, uint32 flags)
{
    Particle *particle;
    if (game->predicting || game->particle_count >= PARTICLE_MAX) return;
    particle = &game->particles[game->particle_count++];
    particle->x = x;
    particle->y = y;
    particle->vx = vx;
    particle->vy = vy;
    particle->life_max = life;
    particle->life = life;
    particle->size = size;
    particle->phase = rng_range(&game->cosmetic_rng, 0.0f, 2.0f * PI);
    particle->flags = flags;
    particle->color = color;
}

static void particle_burst(GameState *game, float x, float y, Color color, uint32 count, float speed)
{
    uint32 i;
    float angle, velocity;
    for (i = 0; i < count; i++)
    {
        angle = rng_range(&game->cosmetic_rng, 0.0f, 2.0f * PI);
        velocity = rng_range(&game->cosmetic_rng, 0.3f, 1.0f) * speed;
        particle_emit(game, x, y, cosf(angle) * velocity, sinf(angle) * velocity - speed * 0.4f,
                      rng_range(&game->cosmetic_rng, 0.35f, 0.8f), rng_range(&game->cosmetic_rng, 0.08f, 0.2f), color, 0u);
    }
}

/* soft dust at the feet: landing, running, jumping */
static void dust_puff(GameState *game, float x, float y, uint32 count, float spread)
{
    uint32 i;
    for (i = 0; i < count; i++)
    {
        float direction = (i & 1u) ? 1.0f : -1.0f;
        particle_emit(game, x + rng_range(&game->cosmetic_rng, -0.2f, 0.2f), y - 0.1f,
                      direction * rng_range(&game->cosmetic_rng, 0.5f, 1.0f) * spread, rng_range(&game->cosmetic_rng, -1.2f, -0.3f),
                      rng_range(&game->cosmetic_rng, 0.3f, 0.55f), rng_range(&game->cosmetic_rng, 0.12f, 0.22f),
                      color_make(210, 196, 176, 255), PF_PUFF | PF_FLOAT);
    }
}

static void pickup_spawn(GameState *game, uint8 item, float x, float y)
{
    Pickup *pickup;
    uint32 index = game->run->pickup_count;
    if (index >= PICKUP_MAX) index = rng_below(&game->run->rng_state, PICKUP_MAX);    /* full: overwrite one */
    else game->run->pickup_count++;
    pickup = &game->pickups[index];
    pickup->item = item;
    pickup->x = x - PICKUP_SIZE * 0.5f;
    pickup->y = y - PICKUP_SIZE * 0.5f;
    pickup->vx = rng_range(&game->run->rng_state, -3.0f, 3.0f);
    pickup->vy = rng_range(&game->run->rng_state, -7.0f, -3.0f);
    pickup->age = 0.0f;
}

static Vector2 player_center(const Player *player)
{
    return vector2_make(player->x + player->width * 0.5f, player->y + player->height * 0.5f);
}

static void player_heal(Player *player, int32 amount, int32 max_health)
{
    player->health = clamp_int32(player->health + amount, 0, max_health);
}

static void announce(GameState *game, const char *message)
{
    snprintf(game->notice, sizeof(game->notice), "%s", message);
    game->notice_time = 2.6f;
}

static uint32 level_cost(const RunState *run)
{
    return 12u + 6u * run->level;
}

/* Browsers fly loot to miners by themselves: wire.h uses this too. */
static float loot_reach(uint32 gear) { return gear & RELIC(RELIC_CACHE) ? 8.0f : 4.0f; }

static int32 health_limit(const RunState *run, const GameConfig *config)
{
    return config->max_health + (int32)run->level - 1 + (has_relic(run, RELIC_STRUCT) ? 4 : 0);
}

#define LEVEL_CAP 20u
static void gain_xp(GameState *game, uint32 amount)
{
    RunState *run = game->run;
    if (run->level == LEVEL_CAP) return;
    run->xp += amount;
    while (run->level < LEVEL_CAP && run->xp >= level_cost(run))
    {
        run->xp -= level_cost(run);
        sound_play(&game->sound, FX_LEVEL);
        run->level++;
        game->player->health++;
        Vector2 center = player_center(game->player);
        particle_burst(game, center.x, center.y, color_make(125, 255, 227, 255), 32u, 10.0f);
        announce(game, TextFormat("LEVEL %u    +1 heart%s", run->level, run->level % 2 == 0 ? "   +1 damage" : ""));
    }
    if (run->level == LEVEL_CAP) run->xp = 0u;
}

typedef struct {
    const char *name, *effect;
    uint8 ore, count, gold;
} Recipe;

static const Recipe RECIPES[RECIPE_COUNT] = {
    { "Copper drill", "Mine 2.2x faster",        TK_COPPER, 3,  4 },
    { "Sunsteel",     "+4 blade damage",         TK_IRON,   2,  6 },
    { "Twinstring",   "Shoot paired arrows",     TK_IRON,   3, 10 },
    { "Prism rod",    "Seek with three sparks",  TK_CRYSTAL,2, 16 },
    { "Sky boots",    "Jump again in the air",   TK_COPPER, 3,  8 },
    { "Rose tonic",   "Drink to mend 5 HP",      TK_AIR,    0, 10 },
    { "Torch kit",    "Pack eight lights",       TK_PLANK,  2,  0 },
};

static int can_forge(const RunState *r, uint32 item)
{
    const Recipe *recipe = &RECIPES[item];
    return !(r->gear & GEAR(item)) && r->gold >= recipe->gold && r->inventory[recipe->ore] >= recipe->count;
}

static int forge(GameState *game, uint32 item)
{
    RunState *r = game->run;
    const Recipe *recipe = &RECIPES[item];
    if (!can_forge(r,item))
    {
        if (r->gear & GEAR(item)) announce(game,"Already equipped");
        else if (r->inventory[recipe->ore] < recipe->count)
            announce(game,TextFormat("Need %u more %s",recipe->count-r->inventory[recipe->ore],TILE_INFO[recipe->ore].name));
        else announce(game,TextFormat("Need %u more gold",recipe->gold-r->gold));
        return 0;
    }
    if (game->net.local)
    {
        game->net.pending_recipe = (uint8)(item+1);
        return 1;
    }
    sound_play(&game->sound, FX_FORGE);
    r->gold -= recipe->gold;
    r->inventory[recipe->ore] -= recipe->count;
    if (item == TONIC) r->tonics++;
    else if (item == TORCHES) r->inventory[TK_TORCH] += 8;
    else r->gear |= GEAR(item);
    if (item == ROD) r->weapon = PRISM;
    if (item == TWIN) r->weapon = BOW;
    if (item == EDGE) r->weapon = BLADE;
    announce(game, TextFormat("Forged: %s",recipe->name));
    return 1;
}

static void drink(GameState *game, const GameConfig *config)
{
    int32 limit = health_limit(game->run,config);
    if (!game->run->tonics) announce(game,"Out of tonics    Brew more in the forge");
    else if (game->player->health >= limit) announce(game,"Already at full health");
    else
    {
        sound_play(&game->sound, FX_HEAL);
        game->run->tonics--;
        player_heal(game->player,5,limit);
        particle_burst(game,game->player->x,game->player->y, PINK,20,6);
        announce(game,"Rose tonic    Health restored");
    }
}

static void player_reset_at_spawn(GameState *game, Player *player, uint32 slot)
{
    int32 spawn_x = WORLD_WIDTH / 2;
    uint32 i;
    player->width = 0.8f;
    player->height = 1.8f;
    player->x = (float)spawn_x + 0.1f;
    player->y = (float)game->surface_y[spawn_x] - player->height - 0.01f;
    player->vx = 0.0f;
    player->vy = 0.0f;
    player->invulnerable_timer = 1.5f;
    player->attack_cooldown = 0.0f;
    player->swing_timer = 0.0f;
    player->swing_angle = 0.0f;
    player->coyote_timer = 0.0f;
    player->jump_buffer_timer = 0.0f;
    player->squash = 0.0f;
    player->walk_phase = 0.0f;
    player->on_ground = 0;
    player->facing_left = 0;
    if (network_active(game) && slot && !(game->net.dedicated && slot == 1))
    {
        /* Spread guests along the cleared ledge when there is room: whole tiles
           first, then the eighths between them. */
        static const int32 offsets[] = { 2, -2, 1, -1, 3, -3 };
        uint32 n = slot-1-game->net.dedicated;
        int32 tile = spawn_x + offsets[n % ARRAY_COUNT(offsets)];
        float x = (float)tile + 0.1f + (float)(n / ARRAY_COUNT(offsets) * 3u % 8u) * 0.125f;
        float y = (float)game->surface_y[tile] - player->height - 0.01f;
        if (!world_box_overlaps_solid(game,x,y,player->width,player->height))
        {
            player->x = x;
            player->y = y;
        }
    }
    if (player == game->player)
        for (i = 0; i < SCARF_POINTS; i++) game->scarf[i] = vector2_make(player->x + player->width * 0.5f, player->y + 0.55f + (float)i * 0.25f);
}

static uint32 game_score(const GameState *game)
{
    return game->run->gold + (game->run->floor - 1u) * 100u + game->run->kills * 5u;
}

/* Only with enemy_count below ENEMY_MAX. */
static Enemy *enemy_add(GameState *game, uint8 kind, float x, float y, int32 health, float hop_timer)
{
    Enemy *e = &game->enemies[game->run->enemy_count++];
    e->kind = kind;
    e->width = ENEMY_INFO[kind].width;
    e->height = ENEMY_INFO[kind].height;
    e->x = x;
    e->y = y;
    e->vx = e->vy = e->hurt_timer = e->phase = 0;
    e->health = health;
    e->hop_timer = hop_timer;
    e->on_ground = 0;
    return e;
}

/* Builds the current floor and puts the player at its entrance. */
static void stick_clear(GameState *game)
{
    game->stick_enemy = -1;
    game->stick_weapon = BLADE;
    game->combat_direction = vector2_make(0,0);
    game->mine_delay = 0;
}

static void floor_enter(GameState *game, const GameConfig *config)
{
    int32 x, y;
    world_generate(game, config);
    signs_clear(&game->talk);
    if (network_active(game))
    {
        uint32 slot;
        game->net.frame.epoch++;
        for (slot = 1; slot < DELVE_PLAYERS; slot++)
        {
            Guest *g = &game->net.frame.guests[slot];
            if (!g->id) continue;
            player_reset_at_spawn(game, &g->body, slot);
            player_heal(&g->body,3,health_limit(game->run,config));
            g->tool.progress = 0;
            g->tool.x = g->tool.y = -1;
        }
    }
    for (y = 0; y < WORLD_HEIGHT; y++)
        for (x = 0; x < WORLD_WIDTH; x++) game->explored[y][x] = 0;
    game->minimap_timer = 0.0f;
    player_reset_at_spawn(game, game->player, 0);
    game->run->enemy_count = 0;
    stick_clear(game);
    game->run->pickup_count = 0;
    game->particle_count = 0;
    game->run->mine_x = -1;
    game->run->mine_y = -1;
    game->run->mine_progress = 0.0f;
    game->bolt_count = 0;
    game->blast_count = 0;
    game->chain = 0;
    game->chain_time = 0;
    game->dash_time = game->dash_cooldown = 0;
    game->jumped = 0;
    game->slash_time = 0.0f;
    game->impact_time = 0.0f;
    game->notice_time = 0.0f;
    game->run->seals = 0u;
    game->run->spawn_timer = 3.0f;
    /* A visible first encounter, not a random wait for an off-screen spawn. */
    if (config->enemy_cap && config->enemy_spawn_rate > 0)
    {
        int32 x = WORLD_WIDTH/2 - (game->run->floor == 1 ? 7 : 9);
        enemy_add(game, EK_SLIME, x, game->surface_y[x] - 1, 4 + (int32)game->run->floor*2, 3);
    }
    game->drag_mode = DM_NONE;
    game->camera.target = Vector2Scale(player_center(game->player), TILE_PIXELS);
}

static void run_start(GameState *game, const GameConfig *config)
{
    uint32 i;
    if (config->world_seed > 0) game->run->run_seed = (uint32)config->world_seed;
    else game->run->run_seed = rng_next(&game->run->rng_state) % 100000u;
    game->run->mode = GM_PLAYING;
    game->run->floor = 1u;
    game->run->weapon = BLADE;
    game->run->gear = 0;
    game->run->tonics = 2 + log_tonics(game->found);
    game->run->wardens = 0;
    game->run->show_help = 0;
    game->forge_open = 0;
    game->run->level = 1u;
    game->run->xp = 0u;
    game->run->gold = 0u;
    game->run->kills = 0u;
    game->run->run_time = 0.0f;
    game->run->portal_flash = 1.0f;
    for (i = 0; i < ITEM_COUNT; i++) game->run->inventory[i] = 0u;
    game->run->inventory[TK_TORCH] = 15u;
    game->run->inventory[TK_PLANK] = 10u;
    game->run->hotbar_index = 0u;
    game->run->touch_place = 0;
    game->player->health = config->max_health;
    floor_enter(game, config);
}

static void game_state_init(GameState *game, const GameConfig *config)
{
    game->cosmetic_rng = 1234567;
    game->predicting = 0;
    memset(&game->net, 0, sizeof game->net);
    memset(&game->talk, 0, sizeof game->talk);
    game->talk.serial = game->heard = 1u;
    memset(game->sent, 0, sizeof game->sent);
    game->sent_count = game->unshown = 0u;
    game->signs_saved = 0u;
    game->magic = GAME_MAGIC;
    game->layout_size = (uint32)sizeof(GameState);
    game->ensured_config = NULL;
    game->ensured_reload = -1;
    game->run = NULL;          /* the run's pointers are set by save_bind */
    game->player = NULL;
    game->enemies = NULL;
    game->pickups = NULL;
    game->surface_y = NULL;
    game->tiles = NULL;
    game->explored = NULL;
    game->save_bytes = NULL;   /* a mapping from an older GameState layout (if any) stays mapped; it is one file */
    game->save_size = 0u;
    game->save_timer = 0.0f;
    game->drag_mode = DM_NONE;
    game->camera.offset = vector2_make(0.0f, 0.0f);
    game->camera.target = vector2_make(0.0f, 0.0f);
    game->camera.rotation = 0.0f;
    game->camera.zoom = config->camera_zoom;
    game->light_x0 = 0;
    game->light_y0 = 0;
    game->light_width = 0;
    game->light_height = 0;
    game->shake = 0.0f;
    game->hurt_flash = 0.0f;
    game->ambient_timer = 0.0f;
    game->art_ready = 0;    /* textures of an older layout (if any) leak once; the GPU objects are tiny */
    game->art_reload = -1;
    /* Audio is initialized only by the windowed app, never by headless tests. */
    game->title = 1;
    game->forge_open = game->show_map = game->wait_release = 0;
    game->recipe = 0;
    game->last_mode = GM_PLAYING;
    game->seen_floor = game->forge_told = game->previous_best = 0;
    game->chain = game->seen_chain = game->blast_count = game->slain = 0;
    game->chain_time = game->chain_left = game->idle_time = 0;
    game->found = 0;
    game->mode_time = game->floor_time = 0;
    memset(game->gains, 0, sizeof game->gains);
#if defined(__EMSCRIPTEN__)
    game->touch_mode = EM_ASM_INT({ return matchMedia('(pointer:coarse)').matches ? 1 : 0; });
#else
    game->touch_mode = 0;
#endif
    game->touch_held = 0u;
    game->touch_held_world = 0;
    stick_clear(game);
    game->minimap_timer = 0.0f;
    game->game_save_timer = 0.0f;
    game->save_milliseconds = 0.0f;
}

static void player_damage(GameState *game, Player *player, int32 amount, float from_x)
{
    if (game->predicting) return;
    if (player->invulnerable_timer > 0.0f || game->run->mode != GM_PLAYING || amount <= 0) return;
    if (has_relic(game->run, RELIC_NIL) && rng_below(&game->run->rng_state, 4u) == 0u)
    {
        Vector2 at = player_center(player);
        player->invulnerable_timer = 0.6f;
        sound_play(&game->sound, FX_DASH);
        particle_burst(game, at.x, at.y, RELICS[RELIC_NIL].color, 16u, 5.0f);
        return;
    }
    if (has_relic(game->run, RELIC_UNDEFINED)) amount *= 2;
    if (!network_active(game)) game->chain = 0;     /* a party would lose its chain to anybody's stumble */
    sound_play(&game->sound, FX_HURT);
    player->health -= amount;
    player->invulnerable_timer = 0.9f;
    Vector2 center = player_center(player);
    player->vx = signf(center.x - from_x) * 11.0f;
    player->vy = -9.0f;
    if (player == game->player)
    {
        game->shake = fmaxf(game->shake, 0.6f + 0.2f * (float)amount);
        game->hurt_flash = 1.0f;
    }
    particle_burst(game, center.x, center.y, color_make(220, 40, 50, 255), 14u, 8.0f);
    if (player->health <= 0)
    {
        player->health = 0;
        if (network_active(game)) return; /* co-op respawns after the simulation step */
        sound_play(&game->sound, FX_DEATH);
        game->run->mode = GM_DEAD;
        if (game_score(game) > game->run->best_score) game->run->best_score = game_score(game);
    }
}

typedef struct {
    float move_x;        /* signed fraction of running speed */
    int   jump_pressed;
    int   jump_held;
} PlayerInput;

static Motion motion_load(const GameState *game, const Player *p)
{
    Motion m = { p->x, p->y, p->vx, p->vy, p->coyote_timer, p->jump_buffer_timer,
                 game->dash_time, game->dash_cooldown, p->walk_phase,
                 p->on_ground, p->facing_left, game->jumped, 0 };
    return m;
}

static void motion_store(GameState *game, Player *p, const Motion *m)
{
    p->x = m->x;
    p->y = m->y;
    p->vx = m->vx;
    p->vy = m->vy;
    p->coyote_timer = m->coyote_timer;
    p->jump_buffer_timer = m->jump_buffer_timer;
    p->walk_phase = m->walk_phase;
    p->on_ground = m->on_ground;
    p->facing_left = m->facing_left;
    game->dash_time = m->dash_time;
    game->dash_cooldown = m->dash_cooldown;
    game->jumped = m->jumped;
}

static void dash(GameState *game, float direction)
{
    Player *p = game->player;
    Motion m = motion_load(game, p);
    if (!motion_dash(&m, direction)) return;
    motion_store(game, p, &m);
    p->invulnerable_timer = fmaxf(.24f, p->invulnerable_timer);
    if (!game->predicting) sound_play(&game->sound, FX_DASH);
}

static void player_update(GameState *game, Player *player, const GameConfig *config, PlayerInput input, float dt)
{
    MotionRules rules = { config->move_speed, config->jump_speed, config->gravity, (game->run->gear & GEAR(WINGS)) != 0 };
    MotionInput buttons = { input.move_x, (uint8)!!input.jump_pressed, (uint8)!!input.jump_held, 0, 0 };
    Motion m = motion_load(game, player);
    float feet_x = m.x + PLAYER_WIDTH * 0.5f, feet_y = m.y + PLAYER_HEIGHT;
    float previous_phase = m.walk_phase, fall_speed;
    int was_on_ground = m.on_ground;
    uint32 events = motion_step(game->tiles, &m, &rules, buttons, dt, &fall_speed);
    motion_store(game, player, &m);

    if (events & MOTION_JUMPED)
    {
        if (!game->predicting) sound_play(&game->sound, FX_JUMP);
        player->squash = -0.22f;
        dust_puff(game, feet_x, feet_y, 4u, 2.0f);
    }
    if (events & MOTION_DASHING)
        particle_emit(game, player->x+.4f, player->y+.9f, -player->vx*.2f, 0, .22f, .32f, SKYBLUE, PF_GLOW | PF_FLOAT);
    feet_x = player->x + player->width * 0.5f;
    feet_y = player->y + player->height;
    if (events & MOVE_HIT_FLOOR)
    {
        if ((!was_on_ground || (events & MOTION_JUMPED)) && fall_speed > 8.0f)
        {
            player->squash = mrui_clampf(fall_speed / 90.0f, 0.1f, 0.35f);
            dust_puff(game, feet_x, feet_y, 2u + (uint32)(fall_speed / 8.0f), 3.0f);
        }
        if (fall_speed > 34.0f)
        {
            player_damage(game, player, 1 + (int32)((fall_speed - 34.0f) / 4.0f), player_center(player).x);
            player->vy = 0.0f;
        }
        if (fabsf(player->vx) > 4.0f && floorf(previous_phase / PI) != floorf(player->walk_phase / PI))    /* each footfall */
            dust_puff(game, feet_x, feet_y, 1u, 1.0f);
    }
    /* squash springs back */
    player->squash *= expf(-12.0f * dt);
    if (fabsf(player->squash) < 0.0001f) player->squash = 0;

    player->invulnerable_timer = fmaxf(0.0f,player->invulnerable_timer - dt);
    player->attack_cooldown = fmaxf(0.0f,player->attack_cooldown - dt);
    player->swing_timer = fmaxf(0.0f,player->swing_timer - dt);
}

static void enemy_remove(GameState *game, uint32 index)
{
    game->run->enemy_count--;
    /* A swap must not hand the reticle to the enemy replacing a dead target. */
    if (game->stick_enemy == (int32)index) game->stick_enemy = -1;
    else if (game->stick_enemy == (int32)game->run->enemy_count) game->stick_enemy = (int32)index;
    game->enemies[index] = game->enemies[game->run->enemy_count];
}

static int32 warden_health(const RunState *r)
{
    return ENEMY_INFO[EK_WARDEN].base_health + (int32)(r->floor-1)*32;
}

static void warden_awaken(GameState *game)
{
    RunState *r = game->run;
    if (r->enemy_count == ENEMY_MAX) enemy_remove(game, 0);
    enemy_add(game, EK_WARDEN, game->player->x + 5, game->player->y - 4, warden_health(r), 2.1f);
    sound_play(&game->sound, FX_BOSS);
    game->shake = .9f;
    announce(game, TextFormat("%s    %s", GUARDIANS[floor_guardian(r)].name, GUARDIANS[floor_guardian(r)].advice));
}

static Player *nearest_player(GameState *game, float x, float y);

/* Three relics on the far side of the miner from the gate: take one, the others crumble. */
static void altars_raise(GameState *game)
{
    RunState *r = game->run;
    int32 away = (float)r->portal_x > game->player->x ? -1 : 1, foot = r->portal_y + 2, i, x, y;
    int32 first = clamp_int32((int32)game->player->x + away * 2, 8, WORLD_WIDTH - 9);
    for (i = 0; i <= 6; i++)
    {
        x = first + away * i;
        for (y = foot - 2; y <= foot; y++) if (world_tile_get(game, x, y) != TK_PORTAL) world_tile_set(game, x, y, TK_AIR);
        if (!world_tile_is_solid(game, x, foot + 1)) world_tile_set(game, x, foot + 1, TK_STONE);
    }
    for (i = 0; i < 3; i++) world_tile_set(game, first + away * (1 + i * 2), foot, TK_ALTAR);
}

static void altar_take(GameState *game, int32 x, int32 y)
{
    RunState *r = game->run;
    uint32 relic = altar_relic(game, x, y);
    int32 other;
    sound_play(&game->sound, FX_FORGE);
    if (relic < RELIC_COUNT)
    {
        r->gear |= RELIC(relic);
        if (relic == RELIC_STRUCT) player_heal(game->player, 4, game->player->health + 4);
    }
    else r->gold += 60;
    particle_burst(game, (float)x + 0.5f, (float)y + 0.5f, relic < RELIC_COUNT ? RELICS[relic].color : GOLD, 40u, 11.0f);
    for (other = x - 4; other <= x + 4; other++)
        if (other != x && world_tile_get(game, other, y) == TK_ALTAR)
        {
            world_tile_set(game, other, y, TK_AIR);
            particle_burst(game, (float)other + 0.5f, (float)y + 0.5f, TILE_INFO[TK_STONE].color, 12u, 4.0f);
        }
}

/* The miner who most likely struck the blow: a bolt does not say whose it was. */
static void dash_ready(GameState *game, float x, float y)
{
    Player *p = nearest_player(game, x, y);
    if (p == game->player) game->dash_cooldown = 0;
    else ((Guest *)p)->dash_cooldown = 0;           /* body is a guest's first member */
}

#define CHAIN_SECONDS 4.5f
static void enemy_kill(GameState *game, uint32 index)
{
    Enemy *enemy = &game->enemies[index];
    Vector2 at = vector2_make(enemy->x + enemy->width * 0.5f, enemy->y + enemy->height * 0.5f);
    uint32 twist = floor_twist(game->run), bounty = 1u + game->run->floor;
    particle_burst(game, enemy->x + enemy->width * 0.5f, enemy->y + enemy->height * 0.5f, ENEMY_INFO[enemy->kind].color, 20u, 9.0f);
    game->shake = fmaxf(game->shake, 0.35f);
    game->chain++;
    game->chain_time = CHAIN_SECONDS;
    game->slain |= 1u << enemy->kind;
    bounty += (game->chain < 12u ? game->chain : 12u) / 2u;
    if (enemy->kind == EK_POINTER)
    {
        bounty += 20u + 8u * game->run->floor;
        game->run->tonics++;
    }
    if (game->chain % 5u == 0u) pickup_spawn(game, ITEM_HEART, at.x, at.y);
    if (has_relic(game->run, RELIC_RELOAD)) dash_ready(game, at.x, at.y);
    if (has_relic(game->run, RELIC_ARENA) && game->blast_count < ARRAY_COUNT(game->blasts)) game->blasts[game->blast_count++] = at;
    if (rng_float(&game->run->rng_state) < (has_relic(game->run, RELIC_FREE) ? 0.6f : 0.3f)) pickup_spawn(game, ITEM_HEART, enemy->x + enemy->width * 0.5f, enemy->y);
    if (rng_float(&game->run->rng_state) < 0.5f) pickup_spawn(game, TK_TORCH, enemy->x + enemy->width * 0.5f, enemy->y);
    if (enemy->kind == EK_WISP) pickup_spawn(game,TK_CRYSTAL,enemy->x,enemy->y);
    game->run->gold += bounty * (twist == TWIST_DARK ? 2u : 1u);
    gain_xp(game, enemy->kind != EK_WARDEN && twist == TWIST_LOOP ? 12u : 6u);
    sound_play(&game->sound, FX_KILL);
    game->run->kills++;
    if (enemy->kind == EK_WARDEN)
    {
        RunState *r = game->run;
        int32 x, y;
        /* Bring the deep gate to the player. Leave room to collect drops before crossing. */
        for (x=r->portal_x; x<r->portal_x+2; x++)
            for (y=r->portal_y; y<r->portal_y+3; y++) world_tile_set(game,x,y,TK_AIR);
        r->portal_x = clamp_int32((int32)game->player->x + (game->player->x > WORLD_WIDTH/2 ? -6 : 5), 3, WORLD_WIDTH-5);
        r->portal_y = clamp_int32((int32)ceilf(game->player->y + game->player->height)-3, 0, WORLD_HEIGHT-6);
        for (x=r->portal_x; x<r->portal_x+2; x++)
        {
            for (y=r->portal_y; y<r->portal_y+3; y++) world_tile_set(game,x,y,TK_PORTAL);
            world_tile_set(game,x,y,TK_STONE);
        }
        r->wardens++;
        r->seals = 4;
        r->inventory[TK_CRYSTAL] += 3;
        r->gold += 40;
        game->bolt_count = 0;
        altars_raise(game);
        gain_xp(game, 32);
        announce(game, "GUARDIAN FALLEN    +40 gold    Choose one relic");
    }
    enemy_remove(game, index);
}

static void enemy_hit(GameState *game, uint32 index, int32 damage, float push)
{
    Enemy *e = &game->enemies[index];
    if (has_relic(game->run, RELIC_UNDEFINED)) damage *= 2;
    if (e->kind == EK_POINTER) game->run->gold += 3;        /* it spills some at every blow */
    sound_play(&game->sound, FX_HIT);
    e->health -= damage;
    e->hurt_timer = 0.15f;
    e->vx = push;
    e->vy = -5.0f;
    game->impact_time = 0.045f;
    particle_burst(game, e->x + e->width/2, e->y + e->height/2, color_make(255,230,144,255), 8u, 7.0f);
    if (e->health <= 0) enemy_kill(game, index);
}

/* One ring of the Arena stone per tick, so that a crowd goes up as a wave. */
static void blasts_update(GameState *game)
{
    uint32 count = game->blast_count, i, j;
    Vector2 at[ARRAY_COUNT(game->blasts)];
    memcpy(at, game->blasts, count * sizeof at[0]);
    game->blast_count = 0;                  /* whoever falls now lines up for the next tick */
    for (i = 0; i < count; i++)
    {
        particle_burst(game, at[i].x, at[i].y, RELICS[RELIC_ARENA].color, 24u, 12.0f);
        for (j = game->run->enemy_count; j-- > 0;)
        {
            const Enemy *e = &game->enemies[j];
            float dx = e->x + e->width * 0.5f - at[i].x, dy = e->y + e->height * 0.5f - at[i].y;
            if (dx * dx + dy * dy < 3.5f * 3.5f) enemy_hit(game, j, 4 + (int32)game->run->floor, 6.0f * signf(dx));
        }
    }
}

static void bolt_launch(GameState *game, Vector2 start, float angle, float speed, int32 damage, uint8 kind)
{
    if (game->bolt_count == ARRAY_COUNT(game->bolts)) return;
    Bolt *b = &game->bolts[game->bolt_count++];
    b->at = start;
    b->velocity = vector2_make(cosf(angle)*speed, sinf(angle)*speed);
    b->life = kind == HOSTILE ? 3.2f : 1.15f;
    b->damage = damage;
    b->kind = kind;
}

static void bolts_update(GameState *game, float dt)
{
    for (uint32 i = game->bolt_count; i-- > 0;)
    {
        Bolt *b = &game->bolts[i];
        b->life -= dt;
        if (b->kind == PRISM)
        {
            float best = 12.0f;
            for (uint32 j=0; j<game->run->enemy_count; j++)
            {
                Enemy *e = &game->enemies[j];
                Vector2 to = Vector2Subtract(vector2_make(e->x + e->width/2, e->y + e->height/2), b->at);
                float d = Vector2Length(to);
                if (d < best && d > .01f)
                {
                    best = d;
                    b->velocity = Vector2Lerp(b->velocity, Vector2Scale(to, 22.0f/d), dt*9);
                }
            }
        }
        /* Sub-tile steps stop fast arrows at the first wall even on 30 Hz phones. */
        int steps = 1 + (int)(dt * Vector2Length(b->velocity) * 4);
        for (int step=0; step<steps && b->life>0; step++)
        {
            b->at = Vector2Add(b->at,Vector2Scale(b->velocity, dt/steps));
            if (world_tile_is_solid(game,(int32)floorf(b->at.x),(int32)floorf(b->at.y))) b->life = 0;
            else if (b->kind == HOSTILE)
            {
                Player *p = nearest_player(game,b->at.x,b->at.y);
                if (point_in_box(b->at.x,b->at.y,p->x-.12f,p->y-.12f,p->width+.24f,p->height+.24f))
                {
                    player_damage(game,p,b->damage,b->at.x);
                    b->life = 0;
                }
            }
            else for (uint32 j=0; j<game->run->enemy_count; j++)
            {
                Enemy *e = &game->enemies[j];
                int through = b->kind == BOW && has_relic(game->run, RELIC_RING);
                if (!point_in_box(b->at.x,b->at.y,e->x-.2f,e->y-.2f,e->width+.4f,e->height+.4f)) continue;
                if (through && e->hurt_timer > 0) continue;         /* it is still inside the last one */
                enemy_hit(game,j,b->damage,signf(b->velocity.x)*4);
                if (!through) b->life = 0;
                break;
            }
        }
        if (b->life <= 0)
        {
            particle_burst(game,b->at.x,b->at.y,b->kind == HOSTILE ? RED : GOLD,4,3.0f);
            if (!game->bolt_count) return; /* boss cleared the volley */
            *b = game->bolts[--game->bolt_count];
        }
    }
}

/* Step across tile boundaries from the origin (for the miner's own aim: the miner, not the
   camera or the thumb). The direction is a unit vector.
   For a shot (no tile output), only solid faces stop the ray; for a pick,
   include things like chests and torches. */
static int tile_ray_hit(const GameState *game, Vector2 origin, Vector2 direction, float reach, Vector2 *target)
{
    int x = (int)floorf(origin.x), y = (int)floorf(origin.y);
    int sx = direction.x < 0 ? -1 : 1, sy = direction.y < 0 ? -1 : 1;
    if (direction.x == 0 && direction.y == 0) return 0;
    float dx = direction.x ? 1.0f / fabsf(direction.x) : INFINITY;
    float dy = direction.y ? 1.0f / fabsf(direction.y) : INFINITY;
    float next_x = direction.x ? fabsf(x + (sx > 0) - origin.x) * dx : INFINITY;
    float next_y = direction.y ? fabsf(y + (sy > 0) - origin.y) * dy : INFINITY;
    while (next_x <= reach || next_y <= reach)
    {
        /* An exact corner enters the diagonal cell, not a side it only grazes. */
        float edge = fminf(next_x, next_y);
        if (next_x == edge) { x += sx; next_x += dx; }
        if (next_y == edge) { y += sy; next_y += dy; }
        if (!target)
        {
            if (world_tile_is_solid(game,x,y)) return 1;
            continue;
        }
        uint8 kind = world_tile_get(game, x, y);
        /* When standing across a seam, clear the other foot before the next row. */
        if (direction.x == 0 && direction.y > 0 && kind == TK_AIR)
        {
            const Player *p = game->player;
            int other = (int)(p->x+.001f) == x ? (int)(p->x+p->width-.001f) : (int)(p->x+.001f);
            if (other != x && world_tile_is_solid(game,other,y))
            {
                x = other;
                kind = world_tile_get(game,x,y);
            }
        }
        if (kind == TK_AIR || kind == TK_PORTAL || kind == TK_TABLET) continue;
        if (TILE_INFO[kind].hardness <= 0) return 0;
        Vector2 cell = vector2_make(x + .5f, y + .5f);
        if (Vector2Distance(origin, cell) > reach) return 0;
        *target = cell;
        return 1;
    }
    return 0;
}

static void weapon_fire(GameState *game, const GameConfig *config, float angle, uint32 weapon)
{
    RunState *r = game->run;
    Player *p = game->player;
    Vector2 center = player_center(p);
    int32 power = (int32)(r->level/2 + r->floor/2);
    float haste = has_relic(r, RELIC_IMMEDIATE) ? 0.67f : 1.0f, push = has_relic(r, RELIC_CLUB) ? 20.0f : 11.0f;
    if (p->attack_cooldown > 0) return;
    game->slash_time = 0;
    p->swing_angle = angle;
    p->facing_left = cosf(angle) < 0;
    if (weapon != BLADE)
    {
        int prism = weapon == PRISM;
        int n = (prism ? 3 : (r->gear & GEAR(TWIN)) ? 2 : 1) + has_relic(r, RELIC_UNROLL);
        for (int i=0; i<n; i++)
        {
            float spread = (i - (n-1)*.5f) * (prism ? .65f : .07f);
            bolt_launch(game, center, angle+spread, prism ? 20 : 32, (prism ? 2 : 3) + power, (uint8)weapon);
        }
        sound_play(&game->sound, prism ? FX_MAGIC : FX_BOW);
        p->attack_cooldown = (prism ? .74f : .39f) * haste;
        p->swing_timer = 0;
        return;
    }
    if (r->gear & GEAR(EDGE)) power += 4;
    if (has_relic(r, RELIC_CLUB)) power += 3;
    p->swing_timer = game->slash_time = 0.21f;
    sound_play(&game->sound, FX_SLASH);
    p->attack_cooldown = 0.33f * haste;
    int stick_attack = game->stick_enemy >= 0;
    /* Descending order: a dead foe is replaced by one we have already struck. */
    for (uint32 i = r->enemy_count; i-- > 0;)
    {
        Enemy *e = &game->enemies[i];
        float x = e->x + e->width/2 - center.x, y = e->y + e->height/2 - center.y;
        float distance = sqrtf(x*x + y*y);
        if (distance > fminf(4.0f, config->reach) + e->width/2) continue;
        if (distance > 1.0f && x*cosf(angle) + y*sinf(angle) < 0.24f*distance) continue;
        if (stick_attack && tile_ray_hit(game,player_center(game->player),vector2_make(x,y),1,NULL)) continue;
        enemy_hit(game, i, 4 + power, push * signf(x));
    }
}

/* Tries a few random spots around (not on) the screen for a new enemy. */
/* Find the closest connected player for aggro, despawning and loot. */
static Player *nearest_player(GameState *game, float x, float y)
{
    Player *best = game->player;
    if (network_active(game))
    {
        uint32 slot;
        Vector2 point = vector2_make(x,y);
        float distance = game->net.dedicated ? INFINITY : Vector2DistanceSqr(point, player_center(best));
        for (slot = 1; slot < DELVE_PLAYERS; slot++)
        {
            Guest *guest = &game->net.frame.guests[slot];
            if (guest->id)
            {
                float d = Vector2DistanceSqr(point, player_center(&guest->body));
                if (d < distance) { best = &guest->body; distance = d; }
            }
        }
    }
    return best;
}

static int enemy_of_kind(const GameState *game, uint8 kind)
{
    uint32 i;
    for (i = 0; i < game->run->enemy_count; i++) if (game->enemies[i].kind == kind) return 1;
    return 0;
}

static void enemy_spawn_try(GameState *game, const GameConfig *config)
{
    uint32 attempt;
    int32 x, y, floor_y;
    Vector2 center = player_center(game->player);
    float health_scale;
    Enemy *enemy;
    uint8 kind;

    health_scale = DIFFICULTY_HEALTH_SCALE[config->difficulty];

    if (network_active(game))
    {
        uint32 slot, pick = rng_below(&game->run->rng_state, game->net.count ? game->net.count : 1);
        if (game->net.dedicated) pick++;
        for (slot = 1; slot < DELVE_PLAYERS && pick; slot++)
            if (game->net.frame.guests[slot].id && !--pick)
                center = player_center(&game->net.frame.guests[slot].body);
    }
    for (attempt = 0; attempt < 24u; attempt++)
    {
        float side = (rng_float(&game->run->rng_state) < 0.5f) ? -1.0f : 1.0f;
        x = (int32)(center.x + side * rng_range(&game->run->rng_state, 24.0f, 44.0f));
        y = (int32)(center.y + rng_range(&game->run->rng_state, -16.0f, 16.0f));
        if (x < 3 || x >= WORLD_WIDTH - 3 || y < 2 || y >= WORLD_HEIGHT - 3) continue;
        if (world_tile_is_solid(game, x, y) || world_tile_is_solid(game, x, y - 1) || world_tile_is_solid(game, x + 1, y)) continue;

        kind = (y > game->surface_y[x] + 8 && rng_float(&game->run->rng_state) < 0.5f) ? EK_BAT : EK_SLIME;
        if (kind == EK_BAT && rng_float(&game->run->rng_state) < .38f) kind = EK_WISP;
        if (y > game->surface_y[x] + 8)
        {
            float odds = rng_float(&game->run->rng_state), bugs = floor_twist(game->run) == TWIST_BUGS ? 0.5f : game->run->floor > 1u ? 0.1f : 0.0f;
            if (odds < bugs) kind = EK_BUG;
            else if (odds > 0.96f && !enemy_of_kind(game, EK_POINTER)) kind = EK_POINTER;
        }
        if (kind == EK_SLIME)
        {
            /* drop to the ground below */
            for (floor_y = y; floor_y < y + 12 && !world_tile_is_solid(game, x, floor_y + 1); floor_y++) {}
            if (!world_tile_is_solid(game, x, floor_y + 1)) continue;
            y = floor_y;
        }

        enemy = enemy_add(game, kind, (float)x, (float)y + 1.0f - ENEMY_INFO[kind].height - 0.01f,
                          (int32)((float)ENEMY_INFO[kind].base_health * health_scale) + (int32)game->run->floor * 2,
                          rng_range(&game->run->rng_state, 0.3f, 1.2f));
        if (kind != EK_POINTER) enemy->phase = rng_range(&game->run->rng_state, 0.0f, 2.0f * PI);     /* a pointer's counts its life */
        return;
    }
}

static int enemy_watched(const Enemy *enemy, const Player *player)
{
    float dx = player->x + player->width * 0.5f - (enemy->x + enemy->width * 0.5f);
    return player->facing_left == (dx > 0.0f);
}

static void enemy_array_update(GameState *game, const GameConfig *config, float dt)
{
    uint32 i;
    float dx, dy, distance, speed, target_x, target_y;
    int32 damage;
    uint32 hits;
    Enemy *enemy;
    Player *player = game->player;

    Vector2 center = player_center(player);
    speed = config->enemy_speed * (1.0f + 0.06f * (float)(game->run->floor - 1u));
    damage = DIFFICULTY_DAMAGE[config->difficulty] + (int32)(game->run->floor / 4u);

    if (game->blast_count) blasts_update(game);
    game->chain_time -= dt;
    if (game->chain_time <= 0.0f) game->chain = 0;

    /* spawning */
    game->run->spawn_timer -= dt;
    if (game->run->spawn_timer <= 0.0f)
    {
        float rate = config->enemy_spawn_rate * DIFFICULTY_SPAWN_SCALE[config->difficulty] * (1.0f + 0.25f * (float)(game->run->floor - 1u));
        if (floor_twist(game->run) == TWIST_LOOP) rate *= 2.0f;
        game->run->spawn_timer = (rate > 0.001f) ? rng_range(&game->run->rng_state, 0.5f, 1.5f) / rate : 1.0f;
        if (rate > 0.001f && game->run->enemy_count < (uint32)config->enemy_cap) enemy_spawn_try(game, config);
    }

    for (i = 0; i < game->run->enemy_count;)
    {
        enemy = &game->enemies[i];
        player = nearest_player(game, enemy->x + enemy->width * 0.5f, enemy->y + enemy->height * 0.5f);
        center = player_center(player);
        dx = center.x - (enemy->x + enemy->width * 0.5f);
        dy = center.y - (enemy->y + enemy->height * 0.5f);
        distance = sqrtf(dx * dx + dy * dy);

        if (distance > 80.0f && enemy->kind != EK_WARDEN)
        {
            enemy_remove(game, i);    /* too far away to matter */
            continue;
        }
        if (enemy->kind == EK_POINTER && enemy->phase > 22.0f)
        {
            enemy_remove(game, i);    /* it got away */
            continue;
        }

        enemy->hurt_timer -= dt;
        enemy->phase += dt;

        switch (enemy->kind)
        {
            case EK_WARDEN:
            case EK_WISP:
            {
                int boss = enemy->kind == EK_WARDEN;
                int enraged = boss && enemy->health < warden_health(game->run)/2;
                float wave = sinf(enemy->phase*1.35f);
                enemy->hop_timer -= dt;
                /* A hovering archer winds up, then fires a fan with a dodgeable gap. */
                float speed_limit = boss ? (distance > 15 ? 12 : 5) : 3;
                float offset = boss ? wave*7 : -signf(dx)*5;
                target_x = mrui_clampf(dx+offset, -speed_limit, speed_limit);
                target_y = mrui_clampf(dy-3.5f+cosf(enemy->phase*2), -speed_limit, speed_limit);
                enemy->vx = approachf(enemy->vx,target_x,25*dt);
                enemy->vy = approachf(enemy->vy,target_y,25*dt);
                if (boss)
                {
                    enemy->x += enemy->vx*dt;
                    enemy->y += enemy->vy*dt;
                }
                else world_box_move(game,&enemy->x,&enemy->y,enemy->width,enemy->height,enemy->vx*dt,enemy->vy*dt);
                if (enemy->hop_timer <= 0)
                {
                    Vector2 at = vector2_make(center.x-dx, center.y-dy);
                    uint32 form = boss ? floor_guardian(game->run) : GUARDIAN_WARDEN;
                    float aim = atan2f(dy,dx), pace = enraged ? 9 : 7;
                    if (form == GUARDIAN_DEMON)
                    {
                        /* A whole ring, turned a little further each time: stand in a gap, not still. */
                        int count = enraged ? 16 : 12;
                        for (int j=0; j<count; j++) bolt_launch(game, at, enemy->phase + (float)j*2.0f*PI/(float)count, pace-1, damage, HOSTILE);
                    }
                    else
                    {
                        int count = !boss ? 0 : form == GUARDIAN_ALLOCATOR ? 1 : enraged ? 3 : 2;
                        for (int j=-count; j<=count; j++) bolt_launch(game, at, aim + j*.32f, pace, damage, HOSTILE);
                    }
                    if (form == GUARDIAN_ALLOCATOR && game->run->enemy_count < (enraged ? 14u : 10u))
                        enemy_add(game, enraged ? EK_BAT : EK_SLIME, at.x, at.y, 3 + (int32)game->run->floor, 0.6f);
                    enemy->hop_timer = boss ? (enraged ? 1.18f : 1.75f) + (form == GUARDIAN_WARDEN ? 0.0f : 0.35f) : 2.65f;
                }
            } break;

            case EK_SLIME:
            {
                enemy->vy += config->gravity * 0.8f * dt;
                if (enemy->vy > 40.0f) enemy->vy = 40.0f;
                if (enemy->on_ground)
                {
                    enemy->vx = approachf(enemy->vx, 0.0f, 30.0f * dt);
                    enemy->hop_timer -= dt;
                    if (enemy->hop_timer <= 0.0f)
                    {
                        float direction = (distance < 30.0f) ? signf(dx) : ((rng_float(&game->run->rng_state) < 0.5f) ? -1.0f : 1.0f);
                        enemy->vx = direction * speed * rng_range(&game->run->rng_state, 0.8f, 1.25f);
                        enemy->vy = -rng_range(&game->run->rng_state, 11.0f, 17.0f);
                        enemy->hop_timer = rng_range(&game->run->rng_state, 0.7f, 1.5f);
                        enemy->on_ground = 0;
                    }
                }
                hits = world_box_move(game, &enemy->x, &enemy->y, enemy->width, enemy->height, enemy->vx * dt, enemy->vy * dt);
                if (hits & MOVE_HIT_X) enemy->vx = -enemy->vx * 0.4f;
                if (hits & MOVE_HIT_FLOOR)
                {
                    enemy->vy = 0.0f;
                    enemy->on_ground = 1;
                }
                else
                {
                    enemy->on_ground = 0;
                }
                if (hits & MOVE_HIT_CEILING) enemy->vy = 0.0f;
            } break;

            case EK_BAT:
            {
                if (distance < 26.0f)
                {
                    target_x = dx / (distance + 0.001f);
                    target_y = dy / (distance + 0.001f) + sinf(enemy->phase * 5.0f) * 0.8f;
                }
                else
                {
                    target_x = cosf(enemy->phase * 0.7f);
                    target_y = sinf(enemy->phase * 1.3f);
                }
                enemy->vx = approachf(enemy->vx, target_x * speed * 1.3f, 18.0f * dt);
                enemy->vy = approachf(enemy->vy, target_y * speed * 1.3f, 18.0f * dt);
                hits = world_box_move(game, &enemy->x, &enemy->y, enemy->width, enemy->height, enemy->vx * dt, enemy->vy * dt);
                if (hits & MOVE_HIT_X) enemy->vx = -enemy->vx * 0.6f;
                if (hits & (MOVE_HIT_FLOOR | MOVE_HIT_CEILING)) enemy->vy = -enemy->vy * 0.6f;
            } break;

            case EK_BUG:
            {
                /* It cannot be caught in the act: facing it stops it. Rock does not. */
                float pace = enemy_watched(enemy, player) || distance > 26.0f ? 0.0f : speed * 0.8f;
                enemy->vx = approachf(enemy->vx, dx / (distance + 0.001f) * pace, 40.0f * dt);
                enemy->vy = approachf(enemy->vy, dy / (distance + 0.001f) * pace, 40.0f * dt);
                enemy->x += enemy->vx * dt;
                enemy->y += enemy->vy * dt;
            } break;

            case EK_POINTER:
            {
                /* Away from a miner who comes close, bobbing; along the rock when cornered. */
                float pace = distance < 13.0f ? 8.2f : 1.5f;
                enemy->vx = approachf(enemy->vx, -signf(dx) * pace, 40.0f * dt);
                enemy->vy = approachf(enemy->vy, sinf(enemy->phase * 2.1f) * pace * 0.8f, 40.0f * dt);
                hits = world_box_move(game, &enemy->x, &enemy->y, enemy->width, enemy->height, enemy->vx * dt, enemy->vy * dt);
                if (hits & MOVE_HIT_X) enemy->vy = (enemy->phase - floorf(enemy->phase) < 0.5f ? -1.0f : 1.0f) * pace;
            } break;
        }

        if (game->run->mode == GM_PLAYING && enemy->kind != EK_POINTER &&
            box_overlaps_box(enemy->x, enemy->y, enemy->width, enemy->height, player->x, player->y, player->width, player->height))
        {
            player_damage(game, player, damage, enemy->x + enemy->width * 0.5f);
        }
        i++;
    }
}

static int mine_target(const GameState *game, Vector2 direction, float reach, Vector2 *target)
{
    return tile_ray_hit(game,player_center(game->player),direction,reach,target);
}

enum { TOOL_IDLE, TOOL_USE, TOOL_MINE_ONLY };

/* A block needs an empty tile touching something, one in the bag, and must not trap anyone. */
static int block_fits(const GameState *game, const Player *player, int32 x, int32 y, uint8 item)
{
    uint32 i;
    if (world_tile_get(game, x, y) != TK_AIR || !game->run->inventory[item]) return 0;
    if (world_tile_get(game, x - 1, y) == TK_AIR && world_tile_get(game, x + 1, y) == TK_AIR &&
        world_tile_get(game, x, y - 1) == TK_AIR && world_tile_get(game, x, y + 1) == TK_AIR && y <= game->surface_y[x]) return 0;
    if (!TILE_INFO[item].solid) return 1;
    if (box_overlaps_box((float)x, (float)y, 1.0f, 1.0f, player->x, player->y, player->width, player->height)) return 0;
    if (network_active(game))
    {
        for (i = 0; i < DELVE_PLAYERS; i++)
        {
            const Guest *guest = &game->net.frame.guests[i];
            const Player *other = &guest->body;
            if ((i ? guest->id != 0 : !game->net.dedicated) &&
                box_overlaps_box(x, y, 1, 1, other->x, other->y, other->width, other->height)) return 0;
        }
    }
    for (i = 0; i < game->run->enemy_count; i++)
    {
        const Enemy *enemy = &game->enemies[i];
        if (box_overlaps_box((float)x, (float)y, 1.0f, 1.0f, enemy->x, enemy->y, enemy->width, enemy->height)) return 0;
    }
    return 1;
}

/* The Batch pick: the ore of the same kind that touches this tile, corners too. */
static void vein_break(GameState *game, int32 x, int32 y, uint8 kind)
{
    struct { int32 x, y; } todo[14];
    uint32 count = 1, next;
    todo[0].x = x;
    todo[0].y = y;
    for (next = 0; next < count; next++)
    {
        int32 nx, ny;
        for (ny = todo[next].y - 1; ny <= todo[next].y + 1; ny++)
            for (nx = todo[next].x - 1; nx <= todo[next].x + 1; nx++)
            {
                if (count == ARRAY_COUNT(todo) || world_tile_get(game, nx, ny) != kind) continue;
                world_tile_set(game, nx, ny, TK_AIR);
                pickup_spawn(game, kind, (float)nx + 0.5f, (float)ny + 0.5f);
                particle_burst(game, (float)nx + 0.5f, (float)ny + 0.5f, TILE_INFO[kind].color, 8u, 6.0f);
                todo[count].x = nx;
                todo[count++].y = ny;
            }
    }
}

/* Tools aimed at a point (mouse or touch): melee an enemy there, place a block, or mine. */
static void tool_update(GameState *game, Player *player, Tool *tool, const GameConfig *config, Vector2 mouse_tiles, int use, int place, float dt)
{
    Vector2 center = player_center(player);
    float dx, dy, distance, aim_angle, tile_center_x, tile_center_y;
    int32 tile_x, tile_y;
    uint32 i;
    uint8 kind, item;
    int mining = 0;

    dx = mouse_tiles.x - center.x;
    dy = mouse_tiles.y - center.y;
    distance = sqrtf(dx * dx + dy * dy);
    aim_angle = atan2f(dy, dx);
    tile_x = (int32)floorf(mouse_tiles.x);
    tile_y = (int32)floorf(mouse_tiles.y);
    tile_center_x = (float)tile_x + 0.5f;
    tile_center_y = (float)tile_y + 0.5f;

    if (use)
    {
        player->facing_left = (uint8)(dx < 0.0f);

        /* Stick combat is resolved before this point. Never retarget a selected tile. */
        for (i = 0; use == TOOL_USE && !place && i < game->run->enemy_count; i++)
        {
            Enemy *enemy = &game->enemies[i];
            if (point_in_box(mouse_tiles.x, mouse_tiles.y, enemy->x - .35f, enemy->y - .35f, enemy->width + .7f, enemy->height + .7f))
            {
                weapon_fire(game, config, aim_angle, game->run->weapon == BLADE && distance > 4 ? BOW : game->run->weapon);
                return;
            }
        }

        if (distance <= config->reach)
        {
            kind = world_tile_get(game, tile_x, tile_y);
            if (place)
            {
                /* 2. place */
                item = HOTBAR_ITEMS[tool->slot];
                if (block_fits(game, player, tile_x, tile_y, item))
                {
                    world_tile_set(game, tile_x, tile_y, item);
                    sound_play(&game->sound, FX_PLACE);
                    game->run->inventory[item]--;
                    player->swing_timer = 0.12f;
                    player->swing_angle = aim_angle;
                }
            }
            else if (TILE_INFO[kind].hardness > 0.0f)
            {
                /* 3. mine */
                mining = 1;
                if (tile_x != tool->x || tile_y != tool->y)
                {
                    tool->x = tile_x;
                    tool->y = tile_y;
                    tool->progress = 0.0f;
                }
                float power = config->mine_speed * ((game->run->gear & GEAR(DRILL)) ? 2.2f : 1);
                tool->progress += power * dt / TILE_INFO[kind].hardness;
                if (player->swing_timer <= 0.0f)
                {
                    sound_play(&game->sound, FX_MINE);
                    player->swing_timer = 0.25f;
                    player->swing_angle = aim_angle;
                    particle_burst(game, tile_center_x, tile_center_y, TILE_INFO[kind].color, 2u, 4.0f);
                }
                if (tool->progress >= 1.0f)
                {
                    world_tile_set(game, tile_x, tile_y, TK_AIR);
                    if (kind == TK_CACHE)
                    {
                        RunState *r = game->run;
                        sound_play(&game->sound, FX_ORE);
                        r->seals++;
                        r->gold += 8;
                        r->inventory[TK_COPPER] += 3;
                        if (r->seals == 2) r->inventory[TK_IRON] += 2;
                        if (r->seals == 3) r->inventory[TK_CRYSTAL] += 2;
                        announce(game, TextFormat("SEAL %u/3    +8 gold   +3 copper", r->seals));
                        r->tonics++;
                        gain_xp(game, 10u);
                        if (r->seals == 3) warden_awaken(game);
                    }
                    if (kind == TK_ALTAR) altar_take(game, tile_x, tile_y);
                    if (kind >= TK_COPPER && kind <= TK_CRYSTAL && has_relic(game->run, RELIC_BATCH)) vein_break(game, tile_x, tile_y, kind);
                    if (TILE_INFO[kind].drop != TK_AIR) pickup_spawn(game, TILE_INFO[kind].drop, tile_center_x, tile_center_y);
                    particle_burst(game, tile_center_x, tile_center_y, TILE_INFO[kind].color, 10u, 6.0f);
                    tool->progress = 0.0f;
                    tool->x = -1;
                    tool->y = -1;
                }
            }
        }
    }
    if (!mining) tool->progress = fmaxf(0.0f, tool->progress - dt * 2.0f);
}

static void local_tool_update(GameState *game, const GameConfig *config, Vector2 aim, int use, int place, float dt)
{
    RunState *r = game->run;
    Tool tool = { r->mine_x, r->mine_y, r->mine_progress, r->hotbar_index };
    tool_update(game, game->player, &tool, config, aim, use, place, dt);
    r->mine_x = tool.x;
    r->mine_y = tool.y;
    r->mine_progress = tool.progress;
}

static Vector2 enemy_center(const Enemy *enemy)
{
    return vector2_make(enemy->x + enemy->width*.5f, enemy->y + enemy->height*.5f);
}

static int stick_update(GameState *game, const GameConfig *config, Vector2 direction, float dt, Vector2 *target)
{
    Player *p = game->player;
    Vector2 origin = player_center(p);
    int32 previous = game->stick_enemy;
    game->stick_enemy = -1;
    float best = INFINITY;
    for (uint32 i = 0; i < game->run->enemy_count; i++)
    {
        const Enemy *enemy = &game->enemies[i];
        Vector2 center = enemy_center(enemy);
        Vector2 to = Vector2Subtract(center, origin);
        float forward = Vector2DotProduct(to, direction);
        if (forward <= 0) continue;
        /* Allow thumb jitter and the target's body, with a little extra leeway
           on an existing lock so a hopping enemy doesn't cause rapid switches. */
        int tracking = (int32)i == previous;
        float side = fabsf(to.x*direction.y - to.y*direction.x);
        float radius = .5f*(fabsf(direction.y)*enemy->width + fabsf(direction.x)*enemy->height);
        float miss = fmaxf(0,side-radius);
        if (miss > forward * (tracking ? .36f : .24f)) continue;
        float distance = Vector2Length(to);
        float score = distance + 4*miss - (tracking ? .7f : 0);
        /* Keep the assist local: no blind shots off screen, in darkness or through terrain. */
        if (score >= best || distance > 18.0f) continue;
        Vector2 offset = Vector2Subtract(Vector2Scale(center,TILE_PIXELS),game->camera.target);
        if (fabsf(offset.x)*game->camera.zoom >= game->camera.offset.x ||
            fabsf(offset.y)*game->camera.zoom >= game->camera.offset.y) continue;
        if (config->lighting && game->light_width > 0 && center.y >= 0)
        {
            int x = (int)floorf(center.x) - game->light_x0;
            int y = (int)floorf(center.y) - game->light_y0;
            if (x<0 || x>=game->light_width || y<0 || y>=game->light_height) continue;
            const float *light = game->light[y][x];
            if (light[0]+light[1]+light[2] <= .3f) continue;
        }
        if (tile_ray_hit(game,player_center(game->player),to,1,NULL)) continue;
        best = score;
        game->stick_enemy = (int32)i;
    }
    if (game->stick_enemy >= 0)
    {
        *target = enemy_center(&game->enemies[game->stick_enemy]);
        Vector2 to = Vector2Subtract(*target,origin);
        uint32 weapon = game->run->weapon;
        if (weapon == BLADE && Vector2Length(to) > fminf(4,config->reach)) weapon = BOW;
        game->stick_weapon = weapon;
        game->combat_direction = direction;
        game->mine_delay = .30f;
        if (to.x != 0) p->facing_left = to.x < 0;
        if (!network_active(game)) weapon_fire(game,config,atan2f(to.y,to.x),weapon);
        return 0;
    }
    /* Do not mine on a momentary loss of lock. Turning or centering is immediate. */
    if (Vector2DotProduct(game->combat_direction,direction) < .90f) game->mine_delay = 0;
    game->mine_delay = fmaxf(0,game->mine_delay-dt);
    int mining = game->mine_delay == 0 && mine_target(game,direction,config->reach,target);
    if (!network_active(game)) local_tool_update(game,config,mining ? *target : origin,mining ? TOOL_MINE_ONLY : TOOL_IDLE,0,dt);
    return mining;
}

/* ---- building with a direction instead of a point ----
   The stick says which way, the miner's own body says which tile, so no finger has to
   cover the spot. Down: under the feet, as soon as a jump makes room. Down and aside:
   a floor ahead of the feet. Aside: the same while walking that way, a wall while
   standing. Up and aside: a stair. Up: a roof. */

#define TORCH_SPACING 4

static int build_straight_down(Vector2 direction)
{
    return direction.y > 0 && fabsf(direction.x) < .38f;     /* an eighth of the circle to each side */
}

static int torch_near(const GameState *game, int32 x, int32 y)
{
    int32 i, j;
    for (j = y - TORCH_SPACING; j <= y + TORCH_SPACING; j++)
        for (i = x - TORCH_SPACING; i <= x + TORCH_SPACING; i++)
            if (world_tile_get(game, i, j) == TK_TORCH) return 1;
    return 0;
}

enum { BUILD_NONE, BUILD_NOW, BUILD_SLOWLY };    /* slowly: a tap is one block, holding goes on */

static int build_target(const GameState *game, const Player *p, const GameConfig *config, uint8 item, Vector2 direction, Vector2 *target)
{
    int32 middle = (int32)floorf(p->x + p->width * .5f);
    int32 floor_y = (int32)ceilf(p->y + p->height - .05f);              /* the row under the feet */
    int side = fabsf(direction.x) < .38f ? 0 : direction.x < 0 ? -1 : 1;
    int32 edge = (int32)floorf(side < 0 ? p->x : p->x + p->width - .001f);
    int32 x = edge + side, y, i;
    int pace = BUILD_NOW, found = 0;
    if (direction.x == 0 && direction.y == 0) return BUILD_NONE;

    if (!TILE_INFO[item].solid)
    {
        /* A light beside the head, or lower or higher. Never a row of them. */
        static const int8 ROWS[3][2] = { { -3, -2 }, { -2, -1 }, { -1, -2 } };
        const int8 *rows = ROWS[direction.y < -.38f ? 0 : direction.y > .3f ? 2 : 1];
        if (!side) x = middle;
        for (i = 0; i < 2 && !found; i++)
        {
            y = floor_y + rows[i];
            if (torch_near(game, x, y)) return BUILD_NONE;
            found = block_fits(game, p, x, y, item);
        }
    }
    else if (!side && direction.y > 0)
    {
        /* The nearest tile below that takes a block: right under the feet, or on the ground in reach. */
        x = middle;
        for (y = floor_y; (float)y + .5f - player_center(p).y <= config->reach && !world_tile_is_solid(game, x, y); y++)
            if ((found = block_fits(game, p, x, y, item)) != 0) break;
    }
    else if (!side)
    {
        x = middle;
        y = (int32)floorf(p->y) - 1;
        found = block_fits(game, p, x, y, item);
    }
    else if (!p->on_ground) return BUILD_NONE;       /* the rest is measured from the ground */
    else if (direction.y < -.38f)
    {
        /* A stair needs something under it first. */
        for (y = floor_y; y >= floor_y - 1 && !found; y--) found = block_fits(game, p, x, y, item);
        y++;
    }
    else if (direction.y > .3f || p->vx * side > 1)
    {
        y = floor_y;
        for (x = middle; x != edge + 3 * side; x += side)
            if ((found = block_fits(game, p, x, y, item)) != 0) break;
    }
    else
    {
        /* At a ledge the floor goes on before a wall starts. */
        pace = BUILD_SLOWLY;
        for (y = floor_y; y >= floor_y - 3 && !found; y--) found = block_fits(game, p, x, y, item);
        y++;
    }
    if (!found) return BUILD_NONE;
    *target = vector2_make((float)x + .5f, (float)y + .5f);
    return pace;
}

/* Returns nonzero while there is a tile to build on; target is that tile. */
static int build_update(GameState *game, const GameConfig *config, Vector2 direction, float dt, Vector2 *target)
{
    Player *p = game->player;
    uint8 item = HOTBAR_ITEMS[game->run->hotbar_index % HOTBAR_COUNT], facing = p->facing_left;
    uint32 before = game->run->inventory[item];
    int pace = build_target(game, p, config, item, direction, target);
    int ready = pace == BUILD_NOW || (pace == BUILD_SLOWLY && p->swing_timer <= 0);
    local_tool_update(game, config, ready ? *target : player_center(p), ready ? TOOL_USE : TOOL_IDLE, 1, dt);
    if (fabsf(direction.x) < .38f) p->facing_left = facing;
    if (pace == BUILD_SLOWLY && game->run->inventory[item] != before) p->swing_timer = .25f;
    return pace != BUILD_NONE;
}

static void dig_down(GameState *game, const GameConfig *config, float dt)
{
    /* Both feet must clear a tile seam before the player can fall. */
    Player *p = game->player;
    int32 y = (int32)(p->y+p->height+.05f), x = (int32)p->x;
    if (!world_tile_is_solid(game,x,y)) x = (int32)(p->x+p->width-.01f);
    /* The drill brakes at an unopened shrine. Manual mining is always allowed. */
    for (uint32 i=1;i<=2;i++)
    {
        Vector2 a = shrine(game,i);
        if (y == (int)a.y+1 && abs(x-(int)a.x) <= (i==1?6:13) && world_tile_get(game,(int)a.x,(int)a.y)==TK_CACHE) return;
    }
    local_tool_update(game,config,vector2_make(x+.5f,y+.5f),1,0,dt);
}

static void pickup_array_update(GameState *game, const GameConfig *config, float dt)
{
    uint32 i, hits;
    float dx, dy, distance;
    int collectable, remove;
    Pickup *pickup;
    Player *player = game->player;
    Vector2 center = player_center(player);

    for (i = 0; i < game->run->pickup_count;)
    {
        pickup = &game->pickups[i];
        player = nearest_player(game, pickup->x + PICKUP_SIZE * 0.5f, pickup->y + PICKUP_SIZE * 0.5f);
        center = player_center(player);
        pickup->age += dt;
        dx = center.x - (pickup->x + PICKUP_SIZE * 0.5f);
        dy = center.y - (pickup->y + PICKUP_SIZE * 0.5f);
        distance = sqrtf(dx * dx + dy * dy);
        collectable = game->run->mode == GM_PLAYING && pickup->age > 0.35f;
        remove = pickup->age > 180.0f;

        if (collectable && distance < 0.9f)
        {
            uint8 item = pickup->item;
            if (item == ITEM_HEART)
            {
                sound_play(&game->sound, FX_HEAL);
                player_heal(player, 3, health_limit(game->run, config));
            }
            else
            {
                game->run->inventory[item]++;
                game->run->gold += TILE_INFO[item].value;
                if (TILE_INFO[item].value) sound_play(&game->sound, FX_ORE);
                if (TILE_INFO[item].value) gain_xp(game, 2u + (uint32)(item - TK_COPPER));
                if (item == TK_CRYSTAL) player_heal(player, 1, health_limit(game->run, config));
            }
            remove = 1;
        }
        else if (collectable && distance < loot_reach(game->run->gear))
        {
            /* magnet: fly straight to the player, through walls */
            pickup->x += dx / distance * 16.0f * dt;
            pickup->y += dy / distance * 16.0f * dt;
        }
        else
        {
            pickup->vy = fminf(pickup->vy + config->gravity * 0.7f * dt, 30.0f);
            hits = world_box_move(game, &pickup->x, &pickup->y, PICKUP_SIZE, PICKUP_SIZE, pickup->vx * dt, pickup->vy * dt);
            if (hits & MOVE_HIT_X) pickup->vx = 0.0f;
            if (hits & (MOVE_HIT_FLOOR | MOVE_HIT_CEILING))
            {
                pickup->vy = 0.0f;
                pickup->vx *= 0.6f;
            }
        }

        if (remove)
        {
            game->run->pickup_count--;
            game->pickups[i] = game->pickups[game->run->pickup_count];    /* swap-remove; recheck slot i */
            continue;
        }
        i++;
    }
}

static void particle_array_update(GameState *game, float dt)
{
    uint32 i;
    Particle *particle;
    for (i = 0; i < game->particle_count;)
    {
        particle = &game->particles[i];
        particle->life -= dt;
        if (particle->life <= 0.0f)
        {
            game->particle_count--;
            game->particles[i] = game->particles[game->particle_count];    /* swap-remove; recheck slot i */
            continue;
        }
        if (particle->flags & PF_WANDER)
        {
            particle->vx += sinf(particle->phase + particle->life * 2.3f) * 3.0f * dt;
            particle->vy += cosf(particle->phase * 1.7f + particle->life * 1.9f) * 3.0f * dt;
        }
        if (particle->flags & PF_PUFF)
        {
            particle->size += dt * 0.35f;
            particle->vx *= expf(-4.0f * dt);
            particle->vy *= expf(-4.0f * dt);
        }
        if (!(particle->flags & PF_FLOAT)) particle->vy += 30.0f * dt;
        particle->x += particle->vx * dt;
        particle->y += particle->vy * dt;
        i++;
    }
}

/* The scarf: a chain tied to the neck. Each link sags and drifts behind, then is pulled back to a fixed length. */
static void scarf_update(GameState *game, float dt, float time)
{
    const Player *player = game->player;
    float behind = player->facing_left ? 1.0f : -1.0f, link = 0.2f;
    uint32 i;
    game->scarf[0] = vector2_make(player->x + player->width * 0.5f + behind * 0.12f, player->y + player->height - 20.0f / TILE_PIXELS);
    for (i = 1; i < SCARF_POINTS; i++)
    {
        Vector2 *point = &game->scarf[i];
        Vector2 offset;
        float length;
        point->x += (behind * 3.0f - player->vx * 0.3f) * dt;
        point->y += (1.2f + sinf(time * 7.0f - (float)i * 0.9f) * 2.0f) * dt;
        offset = Vector2Subtract(*point, game->scarf[i - 1]);
        length = Vector2Length(offset);
        if (length > 0.0001f) *point = Vector2Add(game->scarf[i - 1], Vector2Scale(offset, link / length));
    }
}

/* Life in the scenery: a few random visible tiles per frame may spawn fireflies,
   cave dust, torch embers, crystal sparkles or portal wisps. */
static void ambient_update(GameState *game, int32 x0, int32 y0, int32 x1, int32 y1, float dt)
{
    uint32 sample;
    game->ambient_timer += dt;
    if (game->particle_count + 120u > PARTICLE_MAX || x1 <= x0 || y1 <= y0) return;
    /* A sign that says how this was made. */
    for (sample = 0; sample < TALK_SIGNS; sample++)
    {
        const TalkSign *s = &game->talk.signs[sample];
        if (!s->text[0] || s->x < x0 || s->x > x1 || s->y < y0 || s->y > y1 || rng_float(&game->cosmetic_rng) > dt * 14.0f || !text_has_word(s->text, "handmade")) continue;
        particle_emit(game, (float)s->x + rng_float(&game->cosmetic_rng), (float)s->y + 0.3f, rng_range(&game->cosmetic_rng, -1.4f, 1.4f), rng_range(&game->cosmetic_rng, -2.4f, -0.8f),
                      rng_range(&game->cosmetic_rng, 1.0f, 2.2f), 0.09f, ColorFromHSV(rng_float(&game->cosmetic_rng) * 360.0f, 0.55f, 1.0f), PF_GLOW | PF_FLOAT | PF_WANDER);
    }
    for (sample = 0; sample < 24u; sample++)
    {
        int32 x = x0 + (int32)rng_below(&game->cosmetic_rng, (uint32)(x1 - x0));
        int32 y = y0 + (int32)rng_below(&game->cosmetic_rng, (uint32)(y1 - y0));
        uint8 kind = game->tiles[y][x];
        float roll = rng_float(&game->cosmetic_rng);
        float fx = (float)x + rng_float(&game->cosmetic_rng), fy = (float)y + rng_float(&game->cosmetic_rng);
        if (kind == TK_TORCH && roll < 0.25f)
            particle_emit(game, (float)x + 0.5f, (float)y + 0.25f, rng_range(&game->cosmetic_rng, -0.4f, 0.4f), rng_range(&game->cosmetic_rng, -2.2f, -1.0f),
                          rng_range(&game->cosmetic_rng, 0.6f, 1.2f), 0.06f, color_make(255, 170, 70, 255), PF_GLOW | PF_FLOAT);
        else if (kind == TK_CRYSTAL && roll < 0.04f)
            particle_emit(game, fx, fy, 0.0f, -0.3f, 0.8f, 0.07f, color_make(240, 150, 255, 255), PF_GLOW | PF_FLOAT);
        else if (kind == TK_PORTAL && roll < 0.5f)
            particle_emit(game, fx, fy + 0.5f, rng_range(&game->cosmetic_rng, -0.5f, 0.5f), rng_range(&game->cosmetic_rng, -1.6f, -0.6f),
                          rng_range(&game->cosmetic_rng, 0.8f, 1.6f), 0.08f, color_make(200, 130, 255, 255), PF_GLOW | PF_FLOAT | PF_WANDER);
        else if (kind == TK_AIR && y <= game->surface_y[x] && y > game->surface_y[x] - 6 && roll < 0.012f)
            particle_emit(game, fx, fy, 0.0f, 0.0f, rng_range(&game->cosmetic_rng, 3.0f, 6.0f), 0.06f, color_make(220, 255, 120, 255),
                          PF_GLOW | PF_FLOAT | PF_WANDER);
        else if (kind == TK_AIR && y > game->surface_y[x] + 2 && roll < 0.01f)
            particle_emit(game, fx, fy, rng_range(&game->cosmetic_rng, -0.15f, 0.15f), rng_range(&game->cosmetic_rng, -0.1f, 0.15f),
                          rng_range(&game->cosmetic_rng, 2.0f, 4.0f), 0.05f, color_make(200, 190, 170, 140), PF_FLOAT | PF_WANDER);
    }
}

static int player_touches_portal(const GameState *game, const Player *player)
{
    return box_overlaps_box(player->x, player->y, player->width, player->height,
                            (float)game->run->portal_x, (float)game->run->portal_y, 2.0f, 3.0f);
}

/* ============================================================================
 * 6. Lighting
 *
 * Recomputed every frame for the visible tiles plus a margin, in RGB: sunlight
 * falls straight down each column until it meets a solid tile, emitting tiles
 * add their own colored light, the player's lantern adds a warm pool, then
 * four sweeps spread it with falloff (faster through solid tiles). The result
 * is uploaded as a small texture and multiplied over the world with bilinear
 * filtering, so light is smooth instead of blocky. No caches: editing tiles
 * needs no invalidation. Lit tiles are also marked explored for the minimap.
 * ============================================================================ */

static const float LANTERN_COLOR[3] = { 1.0f, 0.86f, 0.66f };

static void light_map_compute(GameState *game, const GameConfig *config, int32 view_x0, int32 view_y0, int32 view_x1, int32 view_y1)
{
    int32 x, y, x0, y0, x1, y1, width, height, local_x, local_y, pass, channel;
    float sky, dx, dy, distance, lantern, sky_light[3], emission;
    Vector2 center;
    uint8 kind;

    x0 = clamp_int32(view_x0 - LIGHT_MARGIN, 0, WORLD_WIDTH - 1);
    y0 = clamp_int32(view_y0 - LIGHT_MARGIN, 0, WORLD_HEIGHT - 1);
    x1 = clamp_int32(view_x1 + LIGHT_MARGIN, 0, WORLD_WIDTH - 1);
    y1 = clamp_int32(view_y1 + LIGHT_MARGIN, 0, WORLD_HEIGHT - 1);
    width = clamp_int32(x1 - x0 + 1, 1, LIGHT_MAX_W);
    height = clamp_int32(y1 - y0 + 1, 1, LIGHT_MAX_H);
    game->light_x0 = x0;
    game->light_y0 = y0;
    game->light_width = width;
    game->light_height = height;

    if (!config->lighting)
    {
        for (local_y = 0; local_y < height; local_y++)
        {
            for (local_x = 0; local_x < width; local_x++)
            {
                game->light[local_y][local_x][0] = 1.0f;
                game->light[local_y][local_x][1] = 1.0f;
                game->light[local_y][local_x][2] = 1.0f;
                game->explored[y0 + local_y][x0 + local_x] = 1;
            }
        }
        return;
    }

    /* daylight: mostly white, tinted a little by the sky */
    for (channel = 0; channel < 3; channel++) sky_light[channel] = 0.86f + 0.14f * config->sky_color[channel];

    /* 1. sources: sunlight per column, emitting tiles, and per-tile falloff */
    for (local_x = 0; local_x < width; local_x++)
    {
        x = x0 + local_x;
        sky = 1.0f;
        for (y = 0; y < y0 && sky > 0.0f; y++)    /* above the map: only track the sunlight; once blocked it stays blocked */
        {
            kind = game->tiles[y][x];
            if (TILE_INFO[kind].solid) sky = 0.0f;
            else if (kind == TK_LEAVES) sky *= 0.8f;
        }
        for (y = y0; y < y0 + height; y++)
        {
            kind = game->tiles[y][x];
            if (TILE_INFO[kind].solid) sky = 0.0f;
            else if (kind == TK_LEAVES) sky *= 0.8f;
            emission = TILE_INFO[kind].emission;
            game->light[y - y0][local_x][0] = fmaxf(sky * sky_light[0], emission * (float)TILE_INFO[kind].glow.r / 255.0f);
            game->light[y - y0][local_x][1] = fmaxf(sky * sky_light[1], emission * (float)TILE_INFO[kind].glow.g / 255.0f);
            game->light[y - y0][local_x][2] = fmaxf(sky * sky_light[2], emission * (float)TILE_INFO[kind].glow.b / 255.0f);
            game->light_decay[y - y0][local_x] = TILE_INFO[kind].solid ? 0.3f : 0.075f;
        }
    }

    /* 2. the player's lantern */
    center = player_center(game->player);
    for (local_y = 0; local_y < height; local_y++)
    {
        dy = (float)(y0 + local_y) + 0.5f - center.y;
        if (fabsf(dy) > config->light_radius) continue;
        for (local_x = 0; local_x < width; local_x++)
        {
            dx = (float)(x0 + local_x) + 0.5f - center.x;
            distance = sqrtf(dx * dx + dy * dy);
            if (distance >= config->light_radius) continue;
            lantern = 1.0f - distance / config->light_radius;
            lantern = lantern * (2.0f - lantern);
            for (channel = 0; channel < 3; channel++)
            {
                game->light[local_y][local_x][channel] = fmaxf(game->light[local_y][local_x][channel], lantern * LANTERN_COLOR[channel]);
            }
        }
    }

    /* 3. spread: left, right, down, up; twice so light turns corners */
    for (pass = 0; pass < 2; pass++)
    {
        for (local_y = 0; local_y < height; local_y++)
        {
            float (*row)[3] = game->light[local_y];
            const float *decay = game->light_decay[local_y];
            for (local_x = 1; local_x < width; local_x++)
                for (channel = 0; channel < 3; channel++)
                    row[local_x][channel] = fmaxf(row[local_x][channel], row[local_x - 1][channel] - decay[local_x]);
            for (local_x = width - 1; local_x-- > 0;)
                for (channel = 0; channel < 3; channel++)
                    row[local_x][channel] = fmaxf(row[local_x][channel], row[local_x + 1][channel] - decay[local_x]);
        }
        for (local_x = 0; local_x < width; local_x++)
        {
            for (local_y = 1; local_y < height; local_y++)
                for (channel = 0; channel < 3; channel++)
                    game->light[local_y][local_x][channel] = fmaxf(game->light[local_y][local_x][channel],
                                                                   game->light[local_y - 1][local_x][channel] - game->light_decay[local_y][local_x]);
            for (local_y = height - 1; local_y-- > 0;)
                for (channel = 0; channel < 3; channel++)
                    game->light[local_y][local_x][channel] = fmaxf(game->light[local_y][local_x][channel],
                                                                   game->light[local_y + 1][local_x][channel] - game->light_decay[local_y][local_x]);
        }
    }

    /* 4. what the player has seen, for the minimap */
    for (local_y = 0; local_y < height; local_y++)
    {
        for (local_x = 0; local_x < width; local_x++)
        {
            const float *light = game->light[local_y][local_x];
            if (light[0] + light[1] + light[2] > 0.3f) game->explored[y0 + local_y][x0 + local_x] = 1;
        }
    }
}

/* ============================================================================
 * 7. Art and rendering
 *
 * All art is procedural. art_bake paints every tile into an atlas once (and
 * again after each hot reload, so edits here show live): each solid kind has
 * 2 variants x 16 edge masks, where the mask says which sides face open air
 * and get an outline, a highlight and rounded corners. Decorations (grass
 * tufts, flowers, mushrooms, pebbles, stalactites) are chosen per tile by hash,
 * so they need no storage.
 *
 * Frame order: sky, sun, clouds, mountains (screen space) -> cave walls,
 * tiles, decorations, entities (world) -> light multiplied over the world ->
 * additive glows -> vignette and HUD.
 * ============================================================================ */

static Rectangle atlas_cell(uint32 row, uint32 column)
{
    return rectangle_make((float)(column * ATLAS_CELL + 1u), (float)(row * ATLAS_CELL + 1u), 16.0f, 16.0f);
}

/* distance gap between the two nearest of five feature points, wrapped so the tile repeats seamlessly */
static float art_voronoi_edge(int32 px, int32 py, uint32 seed)
{
    float best = 1e9f, second = 1e9f, dx, dy, distance;
    int32 i, offset_x, offset_y;
    for (i = 0; i < 5; i++)
    {
        float fx = (float)(hash_tile(i, 0, seed) % 16u) + 0.5f, fy = (float)(hash_tile(i, 1, seed) % 16u) + 0.5f;
        for (offset_y = -16; offset_y <= 16; offset_y += 16)
        {
            for (offset_x = -16; offset_x <= 16; offset_x += 16)
            {
                dx = (float)px + 0.5f - (fx + (float)offset_x);
                dy = (float)py + 0.5f - (fy + (float)offset_y);
                distance = sqrtf(dx * dx + dy * dy);
                if (distance < best) { second = best; best = distance; }
                else if (distance < second) second = distance;
            }
        }
    }
    return second - best;
}

static Color art_ore_pixel(uint8 kind, uint32 variant, int32 px, int32 py, Color base)
{
    uint32 blob, seed = 4001u + (uint32)kind * 31u + variant * 7u;
    Color ore = TILE_INFO[kind].color;
    for (blob = 0; blob < 3u; blob++)
    {
        float center_x = 3.0f + (float)(hash_tile((int32)blob, 0, seed) % 10u);
        float center_y = 3.0f + (float)(hash_tile((int32)blob, 1, seed) % 10u);
        float radius = 1.7f + (float)(hash_tile((int32)blob, 2, seed) % 9u) * 0.1f;
        float dx = (float)px + 0.5f - center_x, dy = (float)py + 0.5f - center_y;
        float distance = (kind == TK_CRYSTAL) ? fabsf(dx) * 0.8f + fabsf(dy) * 0.55f : sqrtf(dx * dx + dy * dy);
        if (distance < radius)
        {
            float shine = 1.0f - 0.35f * (dx + dy) / radius;                    /* lit from the top left */
            if (kind == TK_CRYSTAL) shine = (dx < 0.0f) ? 1.25f : 0.8f;         /* two facets */
            if (distance < 0.75f && kind != TK_COPPER) shine = 1.5f;            /* glint */
            return color_scale(ore, mrui_clampf(shine, 0.55f, 1.6f));
        }
        if (distance < radius + 0.9f) base = color_scale(base, 0.62f);         /* rim so nuggets read clearly */
    }
    return base;
}

static Color art_base_pixel(uint32 row, uint32 variant, int32 px, int32 py)
{
    uint32 seed = row * 977u + variant * 131u + 7u;
    float n = noise_value_2d((float)px * 0.3f, (float)py * 0.3f, seed);
    uint32 h = hash_tile(px, py, seed);
    Color dirt = TILE_INFO[TK_DIRT].color, stone = TILE_INFO[TK_STONE].color, c = BLANK;
    float edge;

    switch (row)
    {
        case TK_DIRT:
        case TK_GRASS:
        case ART_ROW_WALL_DIRT:
        {
            c = color_scale(dirt, 0.8f + 0.32f * n);
            if (h % 19u == 0u) c = color_scale(dirt, 1.3f);          /* pebble */
            else if (h % 23u == 0u) c = color_scale(dirt, 0.6f);     /* root fleck */
        } break;

        case TK_STONE:
        case TK_COPPER:
        case TK_IRON:
        case TK_GOLD:
        case TK_CRYSTAL:
        case ART_ROW_WALL_STONE:
        {
            edge = art_voronoi_edge(px, py, 500u + variant);
            c = color_scale(stone, 0.86f + 0.22f * n);
            if (edge < 1.0f) c = color_scale(c, 0.66f);
            else if (edge < 2.0f) c = color_scale(c, 0.88f);
            else if (h % 17u == 0u) c = color_scale(c, 1.18f);
            if (row >= TK_COPPER && row <= TK_CRYSTAL) c = art_ore_pixel((uint8)row, variant, px, py, c);
        } break;

        case TK_BEDROCK:
        {
            edge = art_voronoi_edge(px, py, 900u + variant);
            c = color_scale(TILE_INFO[TK_BEDROCK].color, 0.8f + 0.4f * n);
            if (edge < 1.2f) c = color_make(18, 14, 24, 255);
            else if (h % 29u == 0u) c = color_make(90, 60, 120, 255);
        } break;

        case TK_PLANK:
        {
            int32 board = py / 4;
            float grain = noise_value_2d((float)px * 0.12f, (float)py * 1.1f + (float)board * 5.0f, seed);
            c = color_scale(TILE_INFO[TK_PLANK].color, (0.9f + 0.1f * (float)((board + (int32)variant) & 1)) * (0.85f + 0.25f * grain));
            if (py % 4 == 3) c = color_scale(TILE_INFO[TK_PLANK].color, 0.55f);
            if ((px == 1 || px == 14) && py % 4 == 1) c = color_make(70, 64, 60, 255);    /* nails */
        } break;

        case TK_TRUNK:
        {
            float bark = noise_value_2d((float)px * 0.9f, (float)py * 0.15f, seed);
            if (px < 3 || px > 12) return BLANK;
            c = color_scale(TILE_INFO[TK_TRUNK].color, 0.72f + 0.45f * bark);
            if (px == 3 || px == 12) c = color_scale(TILE_INFO[TK_TRUNK].color, 0.5f);
            else if (px == 4) c = color_scale(c, 1.15f);
        } break;

        case TK_CACHE:
        {
            if (py < 4 || (py == 4 && (px<2 || px>13))) return BLANK;
            c = color_make(47,24,44,255);
            if (px>0 && px<15 && py>4 && py<15)
            {
                c = color_make(143,58,43,255);
                if (py < 8) c = color_make(206,93,42,255);
                if (px==2 || px==13 || py==8 || py==5 || py==14) c = GOLD;
                if (py==9) c = color_make(57,30,40,255);
                if (px>=6 && px<=9 && py>=7 && py<=11) c = color_make(255,230,123,255);
                if (px>=7 && px<=8 && py>=8 && py<=10) c = color_make(13,69,69,255);
            }
        } break;
        case TK_ALTAR:      /* a worn plinth; the relic floats above it */
        {
            if (py < 7) return BLANK;
            if (py < 10) { c = color_make(150, 164, 186, 255); if (py == 7) c = color_make(212, 226, 240, 255); }
            else if (px < 3 || px > 12) return BLANK;
            else c = color_scale(color_make(96, 108, 132, 255), px < 6 ? 1.15f : px > 10 ? 0.75f : 0.95f);
            if (py == 10 || py == 15) c = color_make(44, 50, 70, 255);
        } break;
        case TK_TABLET:
        {
            if (px < 3 || px > 12 || py < 2 || (py < 4 && (px < 5 || px > 10))) return BLANK;
            c = color_scale(color_make(104, 126, 146, 255), 0.85f + 0.3f * n);
            if (px == 3 || px == 12 || py == 2) c = color_make(52, 62, 82, 255);
            else if (py > 4 && py < 14 && py % 2 == 1 && px > 4 && px < 11 - (int32)(hash_tile(py, 1, seed) % 4u)) c = color_make(160, 232, 255, 255);
        } break;
        case TK_LEAVES:
        {
            float clump = noise_value_2d((float)px * 0.45f, (float)py * 0.45f, seed);
            if (clump < 0.22f) return BLANK;
            c = color_scale(TILE_INFO[TK_LEAVES].color, 0.68f + 0.65f * clump);
            if (h % 13u == 0u) c = color_make(150, 200, 90, 255);
            c.a = 255;
        } break;

        case TK_TORCH:
        {
            if (px >= 7 && px <= 8 && py >= 7) c = (px == 7) ? color_make(140, 95, 50, 255) : color_make(105, 70, 38, 255);
            else if (px >= 6 && px <= 9 && py >= 5 && py <= 7) c = color_make(70, 50, 40, 255);
        } break;

        default: break;
    }

    if (row == ART_ROW_WALL_DIRT || row == ART_ROW_WALL_STONE)
    {
        c = color_make(c.r * 36 / 100, c.g * 38 / 100, c.b * 46 / 100, 255);    /* darker and a little cooler than the foreground */
        if (row == ART_ROW_WALL_STONE && (py % 8 == 0 || (px + (py / 8) * 8) % 16 == 0)) c = color_scale(c, 0.75f);    /* old masonry */
    }
    return c;
}

/* outline, highlight and rounded corners on the sides that face open air */
static Color art_edge_pixel(uint32 row, uint32 mask, int32 px, int32 py, Color c)
{
    int top = (mask & EDGE_TOP) != 0u, right = (mask & EDGE_RIGHT) != 0u;
    int bottom = (mask & EDGE_BOTTOM) != 0u, left = (mask & EDGE_LEFT) != 0u;
    int32 corner = 1;
    int32 inv_x = 15 - px, inv_y = 15 - py;
    int32 distance = 99;

    if (c.a == 0) return c;
    if (row == TK_LEAVES)
    {
        /* a fluffy round outline instead of a square: cut a noisy circle at the open sides */
        float dx = (float)px - 7.5f, dy = (float)py - 7.5f, inset = 99.0f;
        if (top) inset = fminf(inset, (float)py - 1.2f * noise_value_2d((float)px * 0.6f, 0.0f, 62u));
        if (bottom) inset = fminf(inset, (float)inv_y - 1.6f * noise_value_2d((float)px * 0.6f, 1.0f, 62u));
        if (left) inset = fminf(inset, (float)px - 1.2f * noise_value_2d(2.0f, (float)py * 0.6f, 62u));
        if (right) inset = fminf(inset, (float)inv_x - 1.2f * noise_value_2d(3.0f, (float)py * 0.6f, 62u));
        if ((top && left && dx * dx + dy * dy > 64.0f && dx < 0.0f && dy < 0.0f) || (top && right && dx * dx + dy * dy > 64.0f && dx > 0.0f && dy < 0.0f) ||
            (bottom && left && dx * dx + dy * dy > 64.0f && dx < 0.0f && dy > 0.0f) || (bottom && right && dx * dx + dy * dy > 64.0f && dx > 0.0f && dy > 0.0f))
            return BLANK;
        if (inset < 0.0f) return BLANK;
        if (inset < 1.0f) return color_scale(c, 0.55f);
        if (top && inset < 2.5f) return color_scale(c, 1.2f);
        return c;
    }
    if ((top && left && px + py <= corner) || (top && right && inv_x + py <= corner) ||
        (bottom && left && px + inv_y <= corner) || (bottom && right && inv_x + inv_y <= corner)) return BLANK;

    if (top) distance = py;
    if (left && px < distance) distance = px;
    if (right && inv_x < distance) distance = inv_x;
    if (bottom && inv_y < distance) distance = inv_y;
    if ((top && left && px + py == corner + 1) || (top && right && inv_x + py == corner + 1) ||
        (bottom && left && px + inv_y == corner + 1) || (bottom && right && inv_x + inv_y == corner + 1)) distance = 0;

    if (row == TK_GRASS)
    {
        uint32 h = hash_tile(px, 0, 77u);
        int32 depth = 3 + (int32)(h % 3u);
        Color grass = TILE_INFO[TK_GRASS].color;
        if (top && py <= depth)
        {
            if (py == 0 || distance == 0) return color_make(38, 86, 40, 255);
            if (py == 1) return color_make(140, 208, 96, 255);
            if (py == depth) return color_make(52, 112, 46, 255);
            return color_scale(grass, 0.9f + 0.2f * noise_value_2d((float)px * 0.5f, 3.0f, 9u));
        }
        if ((left && px <= 1 && py <= 3 + (int32)(hash_tile(0, py, 78u) % 4u)) ||
            (right && inv_x <= 1 && py <= 3 + (int32)(hash_tile(1, py, 78u) % 4u))) return color_scale(grass, 0.75f);
    }

    if (distance == 0) return color_scale(c, 0.42f);
    if (top && py == 1) return color_scale(c, 1.25f);
    if (left && px == 1) return color_scale(c, 1.1f);
    if (bottom && inv_y == 1) return color_scale(c, 0.78f);
    if (right && inv_x == 1) return color_scale(c, 0.85f);
    return c;
}

static Color art_decor_pixel(uint32 decor, int32 px, int32 py)
{
    uint32 h = hash_tile((int32)decor, px, 313u);
    float dx, dy;
    switch (decor)
    {
        case DECOR_TUFT + 0: case DECOR_TUFT + 1: case DECOR_TUFT + 2: case DECOR_TUFT + 3:
        {
            int32 blade;
            for (blade = 0; blade < 6; blade++)
            {
                int32 blade_x = 2 + blade * 2 + (int32)(hash_tile(blade, 0, decor) % 2u);
                int32 blade_height = 3 + (int32)(hash_tile(blade, 1, decor) % 6u);
                if (px == blade_x && py >= 16 - blade_height)
                    return (py == 16 - blade_height) ? color_make(160, 220, 110, 255) : ((blade & 1) ? color_make(78, 150, 62, 255) : color_make(98, 172, 72, 255));
            }
        } break;

        case DECOR_FLOWER + 0: case DECOR_FLOWER + 1: case DECOR_FLOWER + 2:
        {
            static const Color PETALS[3] = { { 236, 84, 96, 255 }, { 250, 212, 72, 255 }, { 120, 156, 250, 255 } };
            dx = (float)px - 7.5f;
            dy = (float)py - 7.5f;
            if (fabsf(dx) < 1.1f && fabsf(dy) < 1.1f) return color_make(255, 240, 170, 255);
            if (fabsf(dx) + fabsf(dy) < 3.2f) return color_scale(PETALS[decor - DECOR_FLOWER], (dx + dy < 0.0f) ? 1.1f : 0.85f);
            if ((px == 7 || px == 8) && py > 9) return color_make(70, 140, 60, 255);
            if (py == 12 && (px == 6 || px == 9)) return color_make(90, 160, 70, 255);
        } break;

        case DECOR_MUSHROOM + 0: case DECOR_MUSHROOM + 1:
        {
            Color cap = (decor == DECOR_MUSHROOM) ? color_make(96, 210, 236, 255) : color_make(236, 120, 206, 255);
            dx = (float)px - 7.5f;
            dy = (float)py - 11.0f;
            if (dy < 0.0f && dx * dx + dy * dy * 2.2f < 22.0f)
            {
                if ((h & 7u) == 0u) return color_make(255, 255, 255, 255);    /* spots */
                return color_scale(cap, (dx < 0.0f) ? 1.15f : 0.85f);
            }
            if (px >= 7 && px <= 8 && py >= 11) return color_make(232, 222, 200, 255);
        } break;

        case DECOR_PEBBLE + 0: case DECOR_PEBBLE + 1:
        {
            dx = ((float)px - ((decor == DECOR_PEBBLE) ? 5.5f : 10.0f)) / 3.2f;
            dy = ((float)py - 14.0f) / 2.0f;
            if (dx * dx + dy * dy < 1.0f) return color_scale(TILE_INFO[TK_STONE].color, (dy < -0.2f) ? 1.2f : 0.8f);
        } break;

        case DECOR_STALACTITE + 0: case DECOR_STALACTITE + 1:
        {
            float half_width = (decor == DECOR_STALACTITE) ? 3.2f : 2.2f;
            float length = (decor == DECOR_STALACTITE) ? 11.0f : 7.0f;
            float width_here = half_width * (1.0f - (float)py / length);
            dx = (float)px - 7.5f;
            if ((float)py < length && fabsf(dx) < width_here)
                return color_scale(TILE_INFO[TK_STONE].color, (dx < 0.0f) ? 1.0f : 0.7f);
        } break;
    }
    return BLANK;
}

static Texture2D art_texture_from_pixels(Color *pixels, int32 width, int32 height, int filter)
{
    Image image;
    Texture2D texture;
    image.data = pixels;
    image.width = width;
    image.height = height;
    image.mipmaps = 1;
    image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
    texture = LoadTextureFromImage(image);
    SetTextureFilter(texture, filter);
    SetTextureWrap(texture, TEXTURE_WRAP_CLAMP);    /* also required for non-power-of-two textures on WebGL 1 */
    return texture;
}

/* raylib's built-in font draws a capital X that reads as an H at our sizes ("X Dash", "XP").
   Redraw that one glyph in the font's texture; its width, and so every layout, stays the same. */
static void font_x_redraw(void)
{
    static const char ROWS[10][7] = {
        "......",
        "#....#",
        ".#..#.",
        "..##..",
        "..##..",
        "..##..",
        ".#..#.",
        "#....#",
        "......",
        "......",
    };
    uint8 pixels[10*6*2];      /* gray, alpha */
    Font font = GetFontDefault();
    Rectangle at;
    if (font.texture.id == 0u || font.texture.format != PIXELFORMAT_UNCOMPRESSED_GRAY_ALPHA) return;
    at = font.recs[GetGlyphIndex(font,'X')];
    if (at.width != 6 || at.height != 10) return;      /* another raylib, another font */
    for (int i=0; i<10*6; i++)
    {
        pixels[i*2] = 255;
        pixels[i*2+1] = ROWS[i/6][i%6] == '#' ? 255 : 0;
    }
    UpdateTextureRec(font.texture,at,pixels);
}

static void art_release(GameState *game)
{
    if (!game->art_ready) return;
    UnloadTexture(game->atlas);
    UnloadTexture(game->glow_texture);
    UnloadTexture(game->cloud_texture);
    UnloadTexture(game->vignette_texture);
    UnloadTexture(game->light_texture);
    UnloadTexture(game->minimap_texture);
    game->art_ready = 0;
}

static void art_bake(GameState *game)
{
    int32 x, y, row, column, px, py;
    Color *pixels = game->art_pixels;

    art_release(game);

    /* tile atlas: every cell 18x18 with its border copied from the edge (extruded) */
    for (row = 0; row < ART_ROW_COUNT; row++)
    {
        for (column = 0; column < ATLAS_COLUMNS; column++)
        {
            uint32 variant = (uint32)column / 16u, mask = (uint32)column % 16u;
            int masked = (row < TK_COUNT && TILE_INFO[row].solid) || row == TK_LEAVES;
            for (y = 0; y < ATLAS_CELL; y++)
            {
                for (x = 0; x < ATLAS_CELL; x++)
                {
                    Color c;
                    px = clamp_int32(x - 1, 0, 15);
                    py = clamp_int32(y - 1, 0, 15);
                    if (row == ART_ROW_DECOR) c = art_decor_pixel((uint32)column, px, py);
                    else
                    {
                        c = art_base_pixel((uint32)row, variant, px, py);
                        if (masked) c = art_edge_pixel((uint32)row, mask, px, py, c);
                    }
                    pixels[(row * ATLAS_CELL + y) * ATLAS_WIDTH + column * ATLAS_CELL + x] = c;
                }
            }
        }
    }
    game->atlas = art_texture_from_pixels(pixels, ATLAS_WIDTH, ATLAS_HEIGHT, TEXTURE_FILTER_POINT);

    /* soft round glow: alpha falls off with the square of the distance */
    for (y = 0; y < 64; y++)
    {
        for (x = 0; x < 64; x++)
        {
            float dx = ((float)x + 0.5f - 32.0f) / 32.0f, dy = ((float)y + 0.5f - 32.0f) / 32.0f;
            float falloff = mrui_clampf(1.0f - sqrtf(dx * dx + dy * dy), 0.0f, 1.0f);
            pixels[y * 64 + x] = color_make(255, 255, 255, (int32)(falloff * falloff * 255.0f));
        }
    }
    game->glow_texture = art_texture_from_pixels(pixels, 64, 64, TEXTURE_FILTER_BILINEAR);

    /* cloud: fractal noise inside a soft ellipse, lighter on top */
    for (y = 0; y < 64; y++)
    {
        for (x = 0; x < 128; x++)
        {
            float dx = ((float)x - 64.0f) / 64.0f, dy = ((float)y - 40.0f) / 26.0f;
            float shape = 1.0f - (dx * dx + dy * dy * (dy > 0.0f ? 2.5f : 1.0f));
            float puff = noise_fbm_2d((float)x * 0.06f, (float)y * 0.09f, 4242u, 4u);
            float alpha = mrui_clampf((shape + puff - 0.75f) * 3.0f, 0.0f, 1.0f);
            int32 shade = 255 - (int32)((float)y * 0.9f);
            pixels[y * 128 + x] = color_make(shade, shade, clamp_int32(shade + 6, 0, 255), (int32)(alpha * 255.0f));
        }
    }
    game->cloud_texture = art_texture_from_pixels(pixels, 128, 64, TEXTURE_FILTER_BILINEAR);

    /* vignette: dark corners, clear middle */
    for (y = 0; y < 128; y++)
    {
        for (x = 0; x < 128; x++)
        {
            float dx = ((float)x + 0.5f - 64.0f) / 64.0f, dy = ((float)y + 0.5f - 64.0f) / 64.0f;
            float amount = mrui_clampf((sqrtf(dx * dx + dy * dy) - 0.55f) / 0.85f, 0.0f, 1.0f);
            pixels[y * 128 + x] = color_make(0, 0, 0, (int32)(amount * amount * 210.0f));
        }
    }
    game->vignette_texture = art_texture_from_pixels(pixels, 128, 128, TEXTURE_FILTER_BILINEAR);

    for (x = 0; x < LIGHT_MAX_W * LIGHT_MAX_H; x++) game->light_pixels[x] = WHITE;
    game->light_texture = art_texture_from_pixels(game->light_pixels, LIGHT_MAX_W, LIGHT_MAX_H, TEXTURE_FILTER_BILINEAR);

    for (x = 0; x < WORLD_WIDTH * WORLD_HEIGHT; x++) game->minimap_pixels[x] = BLANK;
    game->minimap_texture = art_texture_from_pixels(game->minimap_pixels, WORLD_WIDTH, WORLD_HEIGHT, TEXTURE_FILTER_POINT);
    game->minimap_timer = 0.0f;
    font_x_redraw();
    game->art_ready = 1;
}

static void glow_draw(const GameState *game, Vector2 center, float radius, Color color)
{
    DrawTexturePro(game->glow_texture, rectangle_make(0.0f, 0.0f, 64.0f, 64.0f),
                   rectangle_make(center.x - radius, center.y - radius, radius * 2.0f, radius * 2.0f), vector2_make(0.0f, 0.0f), 0.0f, color);
}

/* Which decoration (if any) sits in this air tile; derived from the tile hash, never stored. */
static int32 decor_at(const GameState *game, int32 x, int32 y)
{
    uint32 h = hash_tile(x, y, 99u);
    uint8 below = world_tile_get(game, x, y + 1), above = world_tile_get(game, x, y - 1);
    int deep = y > game->surface_y[x] + 3;
    if (below == TK_GRASS)
    {
        if (h % 10u < 6u) return DECOR_TUFT + (int32)((h >> 4) % 4u);
        if (h % 10u < 7u) return DECOR_FLOWER + (int32)((h >> 4) % 3u);
        return -1;
    }
    if (deep && (below == TK_STONE || below == TK_DIRT))
    {
        if (h % 13u == 0u) return DECOR_MUSHROOM + (int32)((h >> 5) % 2u);
        if (h % 9u == 0u) return DECOR_PEBBLE + (int32)((h >> 5) % 2u);
    }
    if (deep && (above == TK_STONE || above == TK_DIRT) && h % 7u == 0u) return DECOR_STALACTITE + (int32)((h >> 6) % 2u);
    return -1;
}

static uint32 tile_edge_mask(const GameState *game, int32 x, int32 y, uint8 kind)
{
    uint32 mask = 0u;
    if (kind == TK_LEAVES)
    {
        /* leaves join leaves, trunks and the ground */
        uint8 neighbor;
        neighbor = world_tile_get(game, x, y - 1); if (neighbor != TK_LEAVES && neighbor != TK_TRUNK && !TILE_INFO[neighbor].solid) mask |= EDGE_TOP;
        neighbor = world_tile_get(game, x + 1, y); if (neighbor != TK_LEAVES && neighbor != TK_TRUNK && !TILE_INFO[neighbor].solid) mask |= EDGE_RIGHT;
        neighbor = world_tile_get(game, x, y + 1); if (neighbor != TK_LEAVES && neighbor != TK_TRUNK && !TILE_INFO[neighbor].solid) mask |= EDGE_BOTTOM;
        neighbor = world_tile_get(game, x - 1, y); if (neighbor != TK_LEAVES && neighbor != TK_TRUNK && !TILE_INFO[neighbor].solid) mask |= EDGE_LEFT;
        return mask;
    }
    if (!world_tile_is_solid(game, x, y - 1)) mask |= EDGE_TOP;
    if (!world_tile_is_solid(game, x + 1, y)) mask |= EDGE_RIGHT;
    if (!world_tile_is_solid(game, x, y + 1)) mask |= EDGE_BOTTOM;
    if (!world_tile_is_solid(game, x - 1, y)) mask |= EDGE_LEFT;
    return mask;
}

static void portal_draw(const GameState *game, float time)
{
    Vector2 center = vector2_make(((float)game->run->portal_x + 1.0f) * TILE_PIXELS, ((float)game->run->portal_y + 1.5f) * TILE_PIXELS);
    int32 ring;
    rlPushMatrix();
    rlTranslatef(center.x, center.y, 0.0f);
    rlScalef(0.62f, 1.0f, 1.0f);
    DrawCircleV(vector2_make(0.0f, 0.0f), 24.0f, color_make(26, 6, 44, 255));
    for (ring = 0; ring < 7; ring++)
    {
        float radius = 23.0f - (float)ring * 3.0f;
        float spin = time * (50.0f + (float)ring * 28.0f) * ((ring & 1) ? 1.0f : -1.0f);
        Color color = ColorLerp(color_make(120, 60, 230, 255), color_make(255, 150, 240, 255), (float)ring / 6.0f);
        DrawRing(vector2_make(0.0f, 0.0f), radius - 1.8f, radius, spin, spin + 230.0f, 24, ColorAlpha(color, 0.85f));
    }
    DrawCircleV(vector2_make(0.0f, 0.0f), 4.0f + sinf(time * 5.0f), color_make(255, 230, 255, 255));
    rlPopMatrix();
}

/* A cut stone in the relic's color. No two turn alike. */
static void relic_draw(uint32 relic, Vector2 at, float size, float time)
{
    Color color = relic < RELIC_COUNT ? RELICS[relic].color : GOLD;
    int sides = 3 + (int)(relic % 4u);
    float turn = time * (relic & 1u ? 40.0f : -40.0f) + (float)relic * 30.0f;
    DrawPoly(at, sides, size + 1.4f, turn, color_make(20, 16, 34, 255));
    DrawPoly(at, sides, size, turn, color);
    DrawPoly(at, sides, size * 0.45f, turn, color_scale(color, 1.5f));
}

static void world_draw(const GameState *game, int32 x0, int32 y0, int32 x1, int32 y1, float time)
{
    int32 x, y, decor;
    uint8 kind;
    uint32 variant;
    Vector2 position;
    Color shadow = color_make(0, 0, 0, 120), clear = color_make(0, 0, 0, 0);

    for (y = y0; y <= y1; y++)
    {
        for (x = x0; x <= x1; x++)
        {
            kind = game->tiles[y][x];
            variant = hash_tile(x, y, 0u) & 1u;
            position = vector2_make((float)x * TILE_PIXELS, (float)y * TILE_PIXELS);

            /* cave wall behind open tiles, with contact shadows under and beside rock */
            if (!TILE_INFO[kind].solid && y > game->surface_y[x])
            {
                uint32 wall_row = (y > game->surface_y[x] + 14) ? ART_ROW_WALL_STONE : ART_ROW_WALL_DIRT;
                DrawTextureRec(game->atlas, atlas_cell(wall_row, variant * 16u), position, WHITE);
                if (world_tile_is_solid(game, x, y - 1)) DrawRectangleGradientV((int)position.x, (int)position.y, 16, 7, shadow, clear);
                if (world_tile_is_solid(game, x - 1, y)) DrawRectangleGradientH((int)position.x, (int)position.y, 5, 16, shadow, clear);
                if (world_tile_is_solid(game, x + 1, y)) DrawRectangleGradientH((int)position.x + 11, (int)position.y, 5, 16, clear, shadow);
            }

            switch (kind)
            {
                case TK_AIR:
                {
                    decor = decor_at(game, x, y);
                    if (decor >= 0) DrawTextureRec(game->atlas, atlas_cell(ART_ROW_DECOR, (uint32)decor), position, WHITE);
                } break;

                case TK_CACHE:
                {
                    DrawTextureRec(game->atlas, atlas_cell(TK_CACHE,0), position, WHITE);
                    Vector2 gem = vector2_make(position.x+8,position.y-6+sinf(time*3)*2);
                    DrawRectanglePro(rectangle_make(gem.x,gem.y,6,6),vector2_make(3,3),45,GOLD);
                    DrawRectanglePro(rectangle_make(gem.x,gem.y,3,3),vector2_make(1.5f,1.5f),45,WHITE);
                } break;
                case TK_ALTAR:
                {
                    uint32 relic = altar_relic(game, x, y);
                    DrawTextureRec(game->atlas, atlas_cell(TK_ALTAR,0), position, WHITE);
                    relic_draw(relic, vector2_make(position.x+8,position.y-1+sinf(time*2.4f+(float)x)*1.5f), 5, time);
                } break;
                case TK_PORTAL: break;    /* drawn once as a whole */

                case TK_TORCH:
                {
                    float flicker = sinf(time * 13.0f + (float)(hash_tile(x, y, 5u) % 100u));
                    DrawTextureRec(game->atlas, atlas_cell(TK_TORCH, 0u), position, WHITE);
                    DrawCircleV(vector2_make(position.x + 8.0f, position.y + 4.5f), 3.4f + flicker * 0.6f, color_make(255, 120, 40, 200));
                    DrawCircleV(vector2_make(position.x + 8.0f, position.y + 5.0f), 2.3f + flicker * 0.3f, color_make(255, 205, 100, 255));
                    DrawCircleV(vector2_make(position.x + 8.0f, position.y + 5.5f), 1.1f, color_make(255, 250, 225, 255));
                } break;

                case TK_TRUNK:
                {
                    DrawTextureRec(game->atlas, atlas_cell(TK_TRUNK, variant * 16u), position, WHITE);
                } break;

                default:
                {
                    DrawTextureRec(game->atlas, atlas_cell(kind, variant * 16u + tile_edge_mask(game, x, y, kind)), position, WHITE);
                } break;
            }
        }
    }

    if (game->run->portal_x + 4 >= x0 && game->run->portal_x - 3 <= x1 && game->run->portal_y + 4 >= y0 && game->run->portal_y - 3 <= y1) portal_draw(game, time);

    /* cracks on the tile being mined: more lines as it weakens */
    if (game->run->mine_progress > 0.0f && game->run->mine_x >= 0)
    {
        float px = (float)game->run->mine_x * TILE_PIXELS, py = (float)game->run->mine_y * TILE_PIXELS;
        float amount = mrui_clampf(game->run->mine_progress, 0.0f, 1.0f);
        Color crack = color_make(16, 12, 10, 230);
        DrawRectangleRec(rectangle_make(px, py, TILE_PIXELS, TILE_PIXELS), color_make(0, 0, 0, (int32)(amount * 90.0f)));
        DrawLineEx(vector2_make(px + 8.0f, py + 8.0f), vector2_make(px + 3.0f, py + 2.0f), 1.0f, crack);
        if (amount > 0.25f) DrawLineEx(vector2_make(px + 8.0f, py + 8.0f), vector2_make(px + 14.0f, py + 5.0f), 1.0f, crack);
        if (amount > 0.5f) DrawLineEx(vector2_make(px + 8.0f, py + 8.0f), vector2_make(px + 6.0f, py + 15.0f), 1.0f, crack);
        if (amount > 0.75f) DrawLineEx(vector2_make(px + 8.0f, py + 8.0f), vector2_make(px + 15.0f, py + 13.0f), 1.0f, crack);
    }
}

static const Color HEART_COLOR = { 232, 52, 72, 255 };
static const Color TARGET_RED = { 255, 87, 94, 255 };

static void heart_draw(float x, float y, float size, Color color)
{
    Color outline = color_scale(color, 0.4f);
    outline.a = color.a;
    DrawCircleV(vector2_make(x + size * 0.3f, y + size * 0.32f), size * 0.3f, outline);
    DrawCircleV(vector2_make(x + size * 0.7f, y + size * 0.32f), size * 0.3f, outline);
    DrawTriangle(vector2_make(x - size * 0.02f, y + size * 0.4f), vector2_make(x + size * 0.5f, y + size * 1.02f),
                 vector2_make(x + size * 1.02f, y + size * 0.4f), outline);
    DrawCircleV(vector2_make(x + size * 0.3f, y + size * 0.32f), size * 0.24f, color);
    DrawCircleV(vector2_make(x + size * 0.7f, y + size * 0.32f), size * 0.24f, color);
    DrawTriangle(vector2_make(x + size * 0.07f, y + size * 0.42f), vector2_make(x + size * 0.5f, y + size * 0.92f),
                 vector2_make(x + size * 0.93f, y + size * 0.42f), color);
    DrawCircleV(vector2_make(x + size * 0.27f, y + size * 0.26f), size * 0.08f, ColorAlpha(WHITE, 0.7f * (float)color.a / 255.0f));
}

static void item_icon_draw(const GameState *game, uint8 item, float x, float y, float size, float alpha)
{
    if (item == ITEM_HEART)
    {
        heart_draw(x, y, size, ColorAlpha(HEART_COLOR, alpha));
        return;
    }
    DrawTexturePro(game->atlas, atlas_cell(item, (item == TK_TORCH || item == TK_TRUNK) ? 0u : 15u),
                   rectangle_make(x, y, size, size), vector2_make(0.0f, 0.0f), 0.0f, ColorAlpha(WHITE, alpha));
    if (item == TK_TORCH) DrawCircleV(vector2_make(x + size * 0.5f, y + size * 0.3f), size * 0.16f, ColorAlpha(color_make(255, 210, 110, 255), alpha));
}

/* A wisp's shot flies straight at the nearest miner and dies on the first rock: warn of the ones
   that can arrive. In co-op that miner may be someone else. */
static int wisp_aim(const GameState *game, Vector2 from, Vector2 *target)
{
    float distance;
    *target = player_center(game->player);
    if (network_active(game))
    {
        uint32 slot;
        for (slot = 0; slot < DELVE_PLAYERS; slot++)
        {
            const Guest *guest = &game->net.frame.guests[slot];
            if (!guest->id || slot == game->net.local) continue;
            Vector2 other = player_center(&guest->body);
            if (Vector2DistanceSqr(from,other) < Vector2DistanceSqr(from,*target)) *target = other;
        }
    }
    distance = Vector2Distance(from,*target);
    return distance <= HOSTILE_RANGE &&
           !tile_ray_hit(game,from,Vector2Normalize(Vector2Subtract(*target,from)),distance,NULL);
}

static void enemy_array_draw(const GameState *game, float time)
{
    uint32 i;
    const Enemy *enemy;
    Vector2 target = player_center(game->player);

    for (i = 0; i < game->run->enemy_count; i++)
    {
        float px, py, width, height, look_x, look_y, look_length;
        Color body;
        enemy = &game->enemies[i];
        px = enemy->x * TILE_PIXELS;
        py = enemy->y * TILE_PIXELS;
        width = enemy->width * TILE_PIXELS;
        height = enemy->height * TILE_PIXELS;
        look_x = target.x - (enemy->x + enemy->width * 0.5f);
        look_y = target.y - (enemy->y + enemy->height * 0.5f);
        look_length = sqrtf(look_x * look_x + look_y * look_y) + 0.001f;
        look_x /= look_length;
        look_y /= look_length;

        switch (enemy->kind)
        {
            case EK_WISP:
            case EK_WARDEN:
            {
                int boss = enemy->kind == EK_WARDEN;
                Vector2 c = vector2_make(px + width/2, py+height/2);
                float rad = width*.5f;
                Color shell = color_make(39,23,65,255);
                Color trim = boss ? color_make(255,202,99,255) : ORANGE;
                Color fire = enemy->hurt_timer > 0 ? WHITE : boss ? GUARDIANS[floor_guardian(game->run)].color : ENEMY_INFO[enemy->kind].color;
                for (int j=0; j<6; j++)
                {
                    float angle = time*1.6f + j*PI/3;
                    Vector2 at = vector2_make(c.x+cosf(angle)*rad*1.26f,c.y+sinf(angle)*rad*1.26f);
                    DrawRectanglePro(rectangle_make(at.x,at.y,rad*.36f,rad*.36f),vector2_make(rad*.18f,rad*.18f),45,trim);
                }
                DrawPoly(c, 8, rad*1.06f, 22.5f, shell);
                DrawPoly(c, 8, rad*.95f, 22.5f, fire);
                DrawPoly(c, 8, rad*.81f, 22.5f, shell);
                for (int j=-1;j<=1;j++)
                {
                    float spike = rad*(j==0 ? 1.62f : 1.33f);
                    DrawLineEx(vector2_make(c.x+j*rad*.55f,c.y-rad*.56f), vector2_make(c.x+j*rad*.87f,c.y-spike),rad*.21f,trim);
                }
                DrawEllipse((int)c.x, (int)c.y, rad*.74f, rad*.42f, fire);
                DrawCircleV(vector2_make(c.x+look_x*rad*.28f,c.y+look_y*rad*.24f),rad*.26f,WHITE);
                if (enemy->hop_timer < .52f)
                {
                    Vector2 aim = target;      /* the Warden's fan flies at any range */
                    DrawCircleLinesV(c, rad*(1+enemy->hop_timer*2),GOLD);
                    if (enemy->kind == EK_WARDEN || wisp_aim(game,enemy_center(enemy),&aim))
                        DrawLineEx(c,Vector2Scale(aim,TILE_PIXELS),1.0f,ColorAlpha(ORANGE,.7f));
                }
            } break;
            case EK_SLIME:
            {
                float squash = mrui_clampf(enemy->vy * 0.025f, -0.3f, 0.3f) + sinf(time * 4.0f + enemy->phase) * 0.04f;
                float body_width = width * (1.0f + squash), body_height = height * (1.0f - squash);
                float body_x = px + (width - body_width) * 0.5f, body_y = py + height - body_height;
                Rectangle shape = rectangle_make(body_x, body_y, body_width, body_height);
                Vector2 eye_left = vector2_make(body_x + body_width * 0.32f, body_y + body_height * 0.45f);
                Vector2 eye_right = vector2_make(body_x + body_width * 0.68f, body_y + body_height * 0.45f);
                body = (enemy->hurt_timer > 0.0f) ? WHITE : ENEMY_INFO[EK_SLIME].color;
                if (enemy->on_ground) DrawEllipse((int)(px + width * 0.5f), (int)(py + height + 0.5f), width * 0.55f, 2.0f, color_make(0, 0, 0, 80));
                DrawRectangleRounded(shape, 0.7f, 8, ColorAlpha(body, 0.82f));
                DrawRectangleRounded(rectangle_make(body_x + body_width * 0.25f, body_y + body_height * 0.45f, body_width * 0.5f, body_height * 0.4f),
                                     0.8f, 6, ColorAlpha(color_scale(body, 0.6f), 0.55f));
                DrawRectangleRoundedLinesEx(shape, 0.7f, 8, 1.0f, color_scale(body, 0.45f));
                DrawEllipse((int)(body_x + body_width * 0.28f), (int)(body_y + body_height * 0.25f), body_width * 0.12f, body_height * 0.1f, ColorAlpha(WHITE, 0.6f));
                DrawCircleV(eye_left, 2.3f, WHITE);
                DrawCircleV(eye_right, 2.3f, WHITE);
                DrawCircleV(vector2_make(eye_left.x + look_x * 0.9f, eye_left.y + look_y * 0.9f), 1.2f, color_make(16, 30, 20, 255));
                DrawCircleV(vector2_make(eye_right.x + look_x * 0.9f, eye_right.y + look_y * 0.9f), 1.2f, color_make(16, 30, 20, 255));
            } break;

            case EK_BAT:
            {
                float flap = sinf(time * 18.0f + enemy->phase);
                Vector2 center = vector2_make(px + width * 0.5f, py + height * 0.5f);
                Color wing, membrane;
                body = (enemy->hurt_timer > 0.0f) ? WHITE : ENEMY_INFO[EK_BAT].color;
                wing = color_scale(body, 0.55f);
                membrane = color_scale(body, 0.85f);
                /* wings: counter-clockwise triangles, tip moves with the flap */
                DrawTriangle(center, vector2_make(center.x - width * 0.9f, center.y - height * 0.2f - flap * height * 0.7f),
                             vector2_make(center.x - width * 0.35f, center.y + height * 0.45f), membrane);
                DrawTriangle(center, vector2_make(center.x + width * 0.35f, center.y + height * 0.45f),
                             vector2_make(center.x + width * 0.9f, center.y - height * 0.2f - flap * height * 0.7f), membrane);
                DrawLineEx(center, vector2_make(center.x - width * 0.9f, center.y - height * 0.2f - flap * height * 0.7f), 1.0f, wing);
                DrawLineEx(center, vector2_make(center.x + width * 0.9f, center.y - height * 0.2f - flap * height * 0.7f), 1.0f, wing);
                DrawTriangle(vector2_make(center.x - 3.0f, center.y - 2.0f), vector2_make(center.x - 1.5f, center.y - 2.0f),
                             vector2_make(center.x - 3.0f, center.y - 6.0f), wing);
                DrawTriangle(vector2_make(center.x + 1.5f, center.y - 2.0f), vector2_make(center.x + 3.0f, center.y - 2.0f),
                             vector2_make(center.x + 3.0f, center.y - 6.0f), wing);
                DrawCircleV(center, height * 0.5f, wing);
                DrawCircleV(center, height * 0.4f, body);
                DrawCircleV(vector2_make(center.x - 1.4f + look_x, center.y - 0.6f), 1.0f, color_make(255, 90, 80, 255));
                DrawCircleV(vector2_make(center.x + 1.4f + look_x, center.y - 0.6f), 1.0f, color_make(255, 90, 80, 255));
            } break;

            case EK_BUG:
            {
                /* Looked at, it is a harmless outline. */
                Vector2 c = vector2_make(px + width * 0.5f, py + height * 0.5f);
                float alpha = enemy_watched(enemy, game->player) ? 0.38f : 1.0f, crawl = alpha < 1.0f ? 0.0f : sinf(time * 22.0f + enemy->phase) * 1.6f;
                int leg;
                body = ColorAlpha((enemy->hurt_timer > 0.0f) ? WHITE : ENEMY_INFO[EK_BUG].color, alpha);
                for (leg = -1; leg <= 1; leg++)
                {
                    DrawLineEx(c, vector2_make(c.x - 9.0f, c.y + (float)leg * 5.0f + crawl), 1.3f, body);
                    DrawLineEx(c, vector2_make(c.x + 9.0f, c.y + (float)leg * 5.0f - crawl), 1.3f, body);
                }
                DrawEllipse((int)c.x, (int)c.y, 5.6f, 7.0f, ColorAlpha(color_make(16, 44, 52, 255), alpha));
                DrawEllipse((int)c.x, (int)c.y, 4.4f, 5.8f, body);
                DrawLineEx(vector2_make(c.x, c.y - 5.0f), vector2_make(c.x, c.y + 5.5f), 1.0f, ColorAlpha(color_make(16, 44, 52, 255), alpha));
                DrawCircleV(vector2_make(c.x - 2.0f + look_x, c.y - 3.0f), 1.2f, ColorAlpha(color_make(255, 60, 90, 255), alpha));
                DrawCircleV(vector2_make(c.x + 2.0f + look_x, c.y - 3.0f), 1.2f, ColorAlpha(color_make(255, 60, 90, 255), alpha));
            } break;

            case EK_POINTER:
            {
                /* An arrow, pointing where it is going. It flickers before it is gone. */
                Vector2 c = vector2_make(px + width * 0.5f, py + height * 0.5f), way = vector2_make(enemy->vx, enemy->vy), side, tip;
                if (enemy->phase > 18.0f && fmodf(time * 12.0f, 2.0f) < 0.8f) break;
                way = Vector2LengthSqr(way) > 0.01f ? Vector2Normalize(way) : vector2_make(1.0f, 0.0f);
                side = vector2_make(way.y, -way.x);
                tip = Vector2Add(c, Vector2Scale(way, 9.0f));
                body = (enemy->hurt_timer > 0.0f) ? WHITE : ENEMY_INFO[EK_POINTER].color;
                DrawLineEx(Vector2Subtract(c, Vector2Scale(way, 8.0f)), c, 5.0f, color_make(92, 56, 20, 255));
                DrawLineEx(Vector2Subtract(c, Vector2Scale(way, 7.0f)), c, 3.0f, body);
                DrawTriangle(Vector2Add(tip, way), Vector2Add(c, Vector2Scale(side, 7.5f)), Vector2Subtract(c, Vector2Scale(side, 7.5f)), color_make(92, 56, 20, 255));
                DrawTriangle(tip, Vector2Add(c, Vector2Scale(side, 5.5f)), Vector2Subtract(c, Vector2Scale(side, 5.5f)), body);
            } break;
        }
    }
}

/* One sprite part relative to the feet, mirrored by facing and scaled by squash. */
typedef struct {
    float feet_x, feet_y;
    float facing;                /* 1 = right, -1 = left */
    float scale_x, scale_y;
} SpriteFrame;

static void sprite_part_draw(const SpriteFrame *frame, float x, float y, float width, float height, Color color, int outline)
{
    float left = (frame->facing > 0.0f) ? x : -(x + width);
    Rectangle rectangle = rectangle_make(frame->feet_x + left * frame->scale_x, frame->feet_y + y * frame->scale_y,
                                         width * frame->scale_x, height * frame->scale_y);
    if (outline)
    {
        rectangle.x -= 1.0f;
        rectangle.y -= 1.0f;
        rectangle.width += 2.0f;
        rectangle.height += 2.0f;
    }
    DrawRectangleRec(rectangle, color);
}

static void player_draw(const GameState *game, const Player *player, const GameConfig *config, float time, uint32 slot)
{
    SpriteFrame frame;
    Color tunic = slot ? ColorFromHSV(fmodf(slot * 137.5f, 360.0f), 0.65f, 0.95f) : color_from_rgb(config->player_color);
    Color tunic_dark = color_scale(tunic, 0.72f), skin = color_make(244, 200, 164, 255), hair = color_make(92, 56, 36, 255);
    Color boots = color_make(70, 48, 36, 255), pants = color_make(58, 62, 96, 255), outline = color_make(24, 18, 22, 255);
    float stride, lift_front, lift_back, arm_angle, swing_progress;
    uint32 i;
    int pass;
    if (sign_says(game, vector2_make(player->x, player->y), "grug"))
    {
        /* Near his sign everybody is a grug: furs, and a club on the back. */
        tunic = color_make(164, 112, 62, 255);
        tunic_dark = color_make(104, 68, 40, 255);
        pants = boots = skin;
    }

    if (game->hurt_flash > 0 && player->invulnerable_timer > 0 && fmodf(time * 16, 2) < .6f) return;

    frame.feet_x = (player->x + player->width * 0.5f) * TILE_PIXELS;
    frame.feet_y = (player->y + player->height) * TILE_PIXELS;
    frame.facing = player->facing_left ? -1.0f : 1.0f;
    frame.scale_x = 1.0f + player->squash * 0.6f;
    frame.scale_y = 1.0f - player->squash;

    /* scarf: a short chain trailing behind, drawn first so it sits behind the body */
    for (i = 1; player == game->player && i < SCARF_POINTS; i++)
    {
        Vector2 a = Vector2Scale(game->scarf[i - 1], TILE_PIXELS), b = Vector2Scale(game->scarf[i], TILE_PIXELS);
        float thickness = 3.2f - (float)i * 0.45f;
        DrawLineEx(a, b, thickness + 2.0f, outline);
        DrawLineEx(a, b, thickness, (i & 1) ? color_make(214, 58, 64, 255) : color_make(236, 84, 80, 255));
    }

    if (has_relic(game->run, RELIC_CLUB))
    {
        Vector2 grip = vector2_make(frame.feet_x - frame.facing * 3.0f, frame.feet_y - 10.0f), top = vector2_make(frame.feet_x - frame.facing * 12.0f, frame.feet_y - 27.0f);
        DrawLineEx(grip, top, 5.0f, outline);
        DrawLineEx(grip, top, 2.6f, RELICS[RELIC_CLUB].color);
        DrawCircleV(top, 4.6f, outline);
        DrawCircleV(top, 3.4f, RELICS[RELIC_CLUB].color);
    }
    if (player->on_ground) DrawEllipse((int)frame.feet_x, (int)frame.feet_y, 7.0f, 1.8f, color_make(0, 0, 0, 70));
    stride = player->on_ground ? sinf(player->walk_phase) * mrui_clampf(fabsf(player->vx) / 5.0f, 0.0f, 1.0f) : 0.0f;
    lift_front = player->on_ground ? fmaxf(0.0f, -stride) * 2.0f : 1.5f;
    lift_back = player->on_ground ? fmaxf(0.0f, stride) * 2.0f : 0.5f;

    /* two passes: a dark silhouette one pixel larger, then the fill, for a clean outline */
    for (pass = 0; pass < 2; pass++)
    {
        int is_outline = (pass == 0);
        sprite_part_draw(&frame, -5.0f - stride * 2.0f, -10.0f - lift_back, 4.0f, 7.0f, is_outline ? outline : color_scale(pants, 0.8f), is_outline);
        sprite_part_draw(&frame, -5.0f - stride * 2.0f, -3.0f - lift_back, 4.0f, 3.0f, is_outline ? outline : color_scale(boots, 0.8f), is_outline);
        sprite_part_draw(&frame, 1.0f + stride * 2.0f, -10.0f - lift_front, 4.0f, 7.0f, is_outline ? outline : pants, is_outline);
        sprite_part_draw(&frame, 1.0f + stride * 2.0f, -3.0f - lift_front, 5.0f, 3.0f, is_outline ? outline : boots, is_outline);
        sprite_part_draw(&frame, -6.0f, -20.0f, 12.0f, 11.0f, is_outline ? outline : tunic, is_outline);
        sprite_part_draw(&frame, -5.0f, -28.0f, 10.0f, 8.0f, is_outline ? outline : skin, is_outline);
        sprite_part_draw(&frame, -6.0f, -29.5f, 12.0f, 3.5f, is_outline ? outline : hair, is_outline);
        sprite_part_draw(&frame, -6.0f, -27.0f, 3.0f, 4.0f, is_outline ? outline : hair, is_outline);
    }
    sprite_part_draw(&frame, -6.0f, -20.0f, 3.0f, 11.0f, tunic_dark, 0);                 /* shade on the back */
    sprite_part_draw(&frame, -6.0f, -20.0f, 12.0f, 1.5f, color_scale(tunic, 1.2f), 0);   /* collar light */
    sprite_part_draw(&frame, -6.0f, -11.5f, 12.0f, 2.0f, color_make(96, 64, 40, 255), 0);
    sprite_part_draw(&frame, 1.0f, -11.5f, 2.0f, 2.0f, color_make(240, 200, 90, 255), 0);
    sprite_part_draw(&frame, 2.0f, -25.0f, 2.0f, 2.5f, color_make(30, 24, 36, 255), 0);
    sprite_part_draw(&frame, 3.5f, -22.5f, 1.5f, 1.0f, color_make(236, 150, 140, 255), 0);

    /* Brass miner's lamp, cap, satchel and travelling cloak. */
    sprite_part_draw(&frame,-7,-31,13,4,outline,0);
    sprite_part_draw(&frame,-6,-32,10,4,color_make(64,106,127,255),0);
    sprite_part_draw(&frame,-6,-30,10,1,color_make(120,186,190,255),0);
    sprite_part_draw(&frame,-6,-28,14,1,color_make(221,145,67,255),0);
    sprite_part_draw(&frame,1,-32,5,5,outline,0);
    sprite_part_draw(&frame,2,-31,3,3,GOLD,0);
    sprite_part_draw(&frame,3,-31,2,2,WHITE,0);
    sprite_part_draw(&frame,-7,-21,13,3,color_make(201,51,60,255),0);
    sprite_part_draw(&frame,-7,-21,13,1,color_make(255,127,81,255),0);
    sprite_part_draw(&frame,-9,-18,4,8,outline,0);
    sprite_part_draw(&frame,-8,-17,3,6,color_make(156,82,46,255),0);

    /* front arm and pickaxe: the arm swings while walking, follows the aim while working */
    arm_angle = 90.0f + stride * 30.0f * frame.facing;
    if (player->swing_timer > 0.0f)
    {
        swing_progress = 1.0f - player->swing_timer / 0.25f;
        arm_angle = (player->swing_angle - 0.9f + swing_progress * 1.8f) * RAD2DEG;
    }
    {
        Vector2 shoulder = vector2_make(frame.feet_x + 1.0f * frame.facing, frame.feet_y - 18.5f * frame.scale_y);
        Vector2 hand = vector2_make(shoulder.x + cosf(arm_angle * DEG2RAD) * 8.0f, shoulder.y + sinf(arm_angle * DEG2RAD) * 8.0f);
        if (game->slash_time > 0)
        {
            Vector2 tip = vector2_make(hand.x+cosf(arm_angle*DEG2RAD)*29,hand.y+sinf(arm_angle*DEG2RAD)*29);
            DrawLineEx(hand,tip,5,outline);
            DrawLineEx(hand,tip,3,game->run->gear & GEAR(EDGE) ? GOLD : SKYBLUE);
            DrawLineEx(hand,tip,1,WHITE);
            DrawCircleV(hand,3,GOLD);
        }
        else if (player->swing_timer > 0.0f)
        {
            float tool_angle = arm_angle * DEG2RAD;
            Vector2 head = vector2_make(hand.x + cosf(tool_angle) * 6.0f, hand.y + sinf(tool_angle) * 6.0f);
            Vector2 normal = vector2_make(-sinf(tool_angle), cosf(tool_angle));
            DrawLineEx(hand, head, 3.0f, outline);
            DrawLineEx(hand, head, 1.6f, color_make(150, 104, 62, 255));
            DrawLineEx(vector2_make(head.x - normal.x * 5.0f, head.y - normal.y * 5.0f), vector2_make(head.x + normal.x * 5.0f, head.y + normal.y * 5.0f),
                       3.4f, outline);
            DrawLineEx(vector2_make(head.x - normal.x * 4.5f, head.y - normal.y * 4.5f), vector2_make(head.x + normal.x * 4.5f, head.y + normal.y * 4.5f),
                       2.0f, color_make(206, 212, 226, 255));
        }
        DrawLineEx(shoulder, hand, 4.6f, outline);
        DrawLineEx(shoulder, hand, 3.0f, tunic_dark);
        DrawCircleV(hand, 1.8f, skin);
    }
}

static void jump_arc_draw(const GameState *game, const GameConfig *config, Color color)
{
    const Player *player = game->player;
    float start_x = player_center(player).x, start_y = player->y + player->height;
    float flight_time = 2.0f * config->jump_speed / config->gravity;
    float run = (player->facing_left ? -1.0f : 1.0f) * config->move_speed;
    float apex = config->jump_speed * config->jump_speed / (2.0f * config->gravity);
    float t, x, y;
    uint32 i;
    for (i = 0; i <= 24u; i++)
    {
        t = flight_time * (float)i / 24.0f;
        x = start_x + run * t;
        y = start_y - config->jump_speed * t + 0.5f * config->gravity * t * t;
        DrawCircleV(vector2_make(x * TILE_PIXELS, y * TILE_PIXELS), 1.6f, color);
    }
    x = start_x + run * flight_time * 0.5f;
    DrawCircleLinesV(vector2_make(x * TILE_PIXELS, (start_y - apex) * TILE_PIXELS), 4.0f, color);
    DrawText(TextFormat("apex %.1f tiles", apex), (int)(x * TILE_PIXELS + 6.0f), (int)((start_y - apex) * TILE_PIXELS - 12.0f), 10, color);
}

static void pickup_array_draw(const GameState *game, float time)
{
    uint32 i;
    for (i = 0; i < game->run->pickup_count; i++)
    {
        const Pickup *pickup = &game->pickups[i];
        float bob = (pickup->vy == 0.0f) ? sinf(time * 4.0f + (float)i) * 1.5f : 0.0f;
        float size = PICKUP_SIZE * TILE_PIXELS * 1.4f;
        item_icon_draw(game, pickup->item, (pickup->x + PICKUP_SIZE * 0.5f) * TILE_PIXELS - size * 0.5f,
                       (pickup->y + PICKUP_SIZE * 0.5f) * TILE_PIXELS - size * 0.5f + bob - 1.0f, size, 1.0f);
    }
}

static void particle_array_draw(const GameState *game, int glowing)
{
    uint32 i;
    for (i = 0; i < game->particle_count; i++)
    {
        const Particle *particle = &game->particles[i];
        float fade = particle->life / particle->life_max;
        Vector2 position = vector2_make(particle->x * TILE_PIXELS, particle->y * TILE_PIXELS);
        float size = particle->size * TILE_PIXELS;
        if (((particle->flags & PF_GLOW) != 0u) != (glowing != 0)) continue;
        if (particle->flags & PF_WANDER) fade *= 0.5f + 0.5f * sinf(particle->phase * 3.0f + particle->life * 4.0f);    /* fireflies blink */
        if (glowing)
        {
            glow_draw(game, position, size * 3.5f, ColorAlpha(particle->color, fade * 0.55f));
            DrawCircleV(position, size * 0.6f, ColorAlpha(particle->color, fade));
        }
        else if (particle->flags & PF_PUFF)
        {
            DrawCircleV(position, size, ColorAlpha(particle->color, fade * 0.5f));
        }
        else
        {
            DrawRectangleRec(rectangle_make(position.x - size * 0.5f, position.y - size * 0.5f, size, size), ColorAlpha(particle->color, fade));
        }
    }
}

/* Everything that shines: drawn additively after the light multiply, so it shows in the dark. */
static void glow_pass_draw(const GameState *game, const GameConfig *config, int32 x0, int32 y0, int32 x1, int32 y1, float time)
{
    int32 x, y, decor;
    uint32 i;
    Vector2 center;

    for (y = y0; y <= y1; y++)
    {
        for (x = x0; x <= x1; x++)
        {
            uint8 kind = game->tiles[y][x];
            center = vector2_make(((float)x + 0.5f) * TILE_PIXELS, ((float)y + 0.5f) * TILE_PIXELS);
            if (kind == TK_TORCH)
            {
                float flicker = 0.85f + 0.15f * sinf(time * 11.0f + (float)(hash_tile(x, y, 5u) % 100u));
                glow_draw(game, vector2_make(center.x, center.y - 3.0f), 46.0f * flicker, color_make(255, 150, 60, 70));
                glow_draw(game, vector2_make(center.x, center.y - 3.0f), 12.0f * flicker, color_make(255, 220, 140, 170));
            }
            else if (kind == TK_CACHE)
            {
                glow_draw(game, center, 48+6*sinf(time*3),color_make(255,158,24,96));
                glow_draw(game, vector2_make(center.x,center.y-14+2*sinf(time*3)), 16, GOLD);
            }
            else if (kind == TK_ALTAR)
            {
                uint32 relic = altar_relic(game, x, y);
                glow_draw(game, vector2_make(center.x,center.y-9), 30+4*sinf(time*2.4f+(float)x), ColorAlpha(relic < RELIC_COUNT ? RELICS[relic].color : GOLD, .5f));
            }
            else if (kind == TK_TABLET) glow_draw(game, center, 15.0f + 2.0f * sinf(time * 1.5f + (float)y), color_make(90, 190, 255, 60));
            else if (kind == TK_CRYSTAL)
            {
                glow_draw(game, center, 20.0f + 3.0f * sinf(time * 2.0f + (float)x), color_make(220, 90, 255, 60));
            }
            else if (kind == TK_AIR)
            {
                decor = decor_at(game, x, y);
                if (decor == DECOR_MUSHROOM) glow_draw(game, vector2_make(center.x, center.y + 1.0f), 15.0f, color_make(80, 200, 255, 70));
                else if (decor == DECOR_MUSHROOM + 1) glow_draw(game, vector2_make(center.x, center.y + 1.0f), 15.0f, color_make(255, 100, 220, 60));
            }
        }
    }

    center = vector2_make(((float)game->run->portal_x + 1.0f) * TILE_PIXELS, ((float)game->run->portal_y + 1.5f) * TILE_PIXELS);
    glow_draw(game, center, 80.0f + 6.0f * sinf(time * 2.0f), color_make(150, 70, 255, 110));
    glow_draw(game, center, 26.0f, color_make(255, 200, 255, 120));

    for (i = 0; i < game->run->pickup_count; i++)
    {
        const Pickup *pickup = &game->pickups[i];
        Color shine = (pickup->item == ITEM_HEART) ? HEART_COLOR : TILE_INFO[pickup->item].color;
        glow_draw(game, vector2_make((pickup->x + PICKUP_SIZE * 0.5f) * TILE_PIXELS, (pickup->y + PICKUP_SIZE * 0.5f) * TILE_PIXELS),
                  9.0f + 2.0f * sinf(time * 5.0f + (float)i), ColorAlpha(shine, 0.35f));
    }

    for (i = 0; i < game->run->enemy_count; i++)
    {
        const Enemy *enemy = &game->enemies[i];
        if (enemy->kind == EK_POINTER || (enemy->kind == EK_BUG && !enemy_watched(enemy, game->player)))
            glow_draw(game, Vector2Scale(enemy_center(enemy), TILE_PIXELS), 22.0f, ColorAlpha(ENEMY_INFO[enemy->kind].color, 0.5f));
        if (enemy->kind != EK_BAT) continue;
        glow_draw(game, vector2_make((enemy->x + enemy->width * 0.5f) * TILE_PIXELS, (enemy->y + enemy->height * 0.5f) * TILE_PIXELS - 0.6f),
                  7.0f, color_make(255, 60, 50, 130));
    }

    if (game->run->mode == GM_PLAYING)
    {
        center = Vector2Scale(player_center(game->player), TILE_PIXELS);
        glow_draw(game, center, config->light_radius * TILE_PIXELS * 0.5f, color_make(255, 200, 140, 14));
    }
    particle_array_draw(game, 1);
}

/* ---- sky ---- */

#include "sky.h"

static void minimap_update(GameState *game, const GameConfig *config)
{
    int32 x, y;
    Color sky = color_scale(color_from_rgb(config->sky_color), 0.7f), cave = color_make(52, 40, 36, 235), fog = color_make(10, 12, 18, 220);
    for (y = 0; y < WORLD_HEIGHT; y++)
    {
        for (x = 0; x < WORLD_WIDTH; x++)
        {
            uint8 kind = game->tiles[y][x];
            Color c;
            if (!game->explored[y][x]) c = fog;
            else if (kind == TK_AIR || kind == TK_LEAVES || kind == TK_TRUNK) c = (y > game->surface_y[x]) ? cave : ((kind == TK_AIR) ? sky : TILE_INFO[kind].color);
            else if (kind == TK_TORCH) c = color_make(255, 200, 90, 255);
            else c = color_scale(TILE_INFO[kind].color, 0.85f);
            c.a = (c.a < 220) ? c.a : 235;
            game->minimap_pixels[y * WORLD_WIDTH + x] = c;
        }
    }
    UpdateTexture(game->minimap_texture, game->minimap_pixels);
}

static void text_shadow_draw(const char *text, int x, int y, int size, Color color)
{
    DrawText(text, x + 1, y + 2, size, color_make(0, 0, 0, 140));
    DrawText(text, x, y, size, color);
}

static void minimap_draw(const GameState *game, int screen_width, float top, float time)
{
    float map_width = 240.0f * mrui_clampf((float)screen_width / 1100.0f, 0.55f, 1.0f), map_height = map_width * 0.5f;
    float scale_x = map_width / (float)WORLD_WIDTH, scale_y = map_height / (float)WORLD_HEIGHT;
    float left = (float)screen_width - map_width - 16.0f;
    Rectangle frame = rectangle_make(left - 4.0f, top - 4.0f, map_width + 8.0f, map_height + 8.0f);
    Vector2 player = player_center(game->player);
    Vector2 portal = vector2_make(left + ((float)game->run->portal_x + 1.0f) * scale_x, top + ((float)game->run->portal_y + 1.5f) * scale_y);
    float pulse = 0.5f + 0.5f * sinf(time * 4.0f);
    float dx = (float)game->run->portal_x + 1.0f - player.x, dy = (float)game->run->portal_y + 1.5f - player.y;

    DrawRectangleRounded(frame, 0.08f, 6, color_make(12, 16, 24, 200));
    DrawTexturePro(game->minimap_texture, rectangle_make(0.0f, 0.0f, (float)WORLD_WIDTH, (float)WORLD_HEIGHT),
                   rectangle_make(left, top, map_width, map_height), vector2_make(0.0f, 0.0f), 0.0f, WHITE);
    DrawRectangleRoundedLinesEx(frame, 0.08f, 6, 1.5f, color_make(120, 140, 170, 150));
    DrawCircleLinesV(portal, 3.0f + pulse * 3.0f, color_make(200, 130, 255, (int32)(255.0f * (1.0f - pulse * 0.5f))));
    DrawCircleV(portal, 2.0f, color_make(220, 160, 255, 255));
    if (network_active(game))
    {
        uint32 i;
        for (i = 0; i < DELVE_PLAYERS; i++)
        {
            const Guest *g = &game->net.frame.guests[i];
            if (g->id && i != game->net.local)
                DrawCircleV(vector2_make(left + g->body.x*scale_x,top + g->body.y*scale_y),2,MRUI_COL_CYAN);
        }
    }
    DrawCircleV(vector2_make(left + player.x * scale_x, top + player.y * scale_y), 2.5f, WHITE);
    DrawCircleLinesV(vector2_make(left + player.x * scale_x, top + player.y * scale_y), 4.0f, ColorAlpha(WHITE, pulse));
    text_shadow_draw(TextFormat("portal %dm", (int32)sqrtf(dx * dx + dy * dy)), (int)left + 5, (int)top + 4, 10, color_make(210, 170, 255, 255));
}

/* ---- touch controls ----
   One layout function, used both to read touches and to draw the buttons,
   so what you see is exactly what you can press. Sizes follow the short
   side of the screen, so phones and tablets in either orientation work. */

#define TB_MOVE    1u
#define TB_RISE    2u
#define TB_JUMP    4u
#define TB_PLACE   8u
#define TB_WEAPON 256u
#define TB_DRINK  512u
#define TB_DASH   1024u
#define TB_FORGE  2048u
#define TB_MINE   4096u
#define TB_MAP    8192u
#define TB_MUTE   16384u    /* TB_MAP << 1 */
#define TB_NOTES  32768u    /* TB_MAP << 2 */
#define VIEW_BUTTONS 3

/* Weapon and Forge. What a fight needs at once is round and next to the thumbs. */
#define ACTION_BUTTONS 2
static const uint32 ACTION_BITS[ACTION_BUTTONS] = { TB_WEAPON, TB_FORGE };
static Rectangle action_button(int i,int w,int h)
{
    float width = 92;
    float y = w >= 680 ? h-55 : 74;
    return rectangle_make(w*.5f+(i-1)*(width+4)+2,y,width,44);
}

/* In a short upright frame, such as the blog's on a phone, the miner stands where these buttons go.
   Only Chat and the notes stay there, one on each side of the quick slots. */
static int view_buttons_short(int w,int h) { return w < 500 && h < 540; }

/* Map, Mute and the field notes, mostly on the left: beside the action buttons, or under the party's size. */
static Rectangle view_button(int i,int w,int h)
{
    int compact = w < 840 || h < 540;
    float y = w < 500 ? 196 : w < 680 ? 74 : compact ? 93 : 127;
    if (view_buttons_short(w,h)) return i==2 ? rectangle_make(fmaxf(w-52,w*.5f+98),124,fminf(44,w*.5f-106),44) : rectangle_make(0,0,0,0);
    /* No room for a third on this side: it goes past the last action button. */
    if (i==2 && w >= 500 && w < 680) return rectangle_make(w*.5f+156,y,44,44);
    return rectangle_make(8+i*48,y,44,44);
}

#define TB_SLOT0  16u        /* TB_SLOT0 << slot */
#define TB_TALK   65536u

typedef struct {
    float   scale;
    Vector2 move, jump, dash, heal, place, mine;
    float   radius, jump_radius, small_radius, stick_radius;
} TouchLayout;

static TouchLayout touch_layout_make(int screen_width, int screen_height)
{
    TouchLayout layout;
    float margin;
    layout.scale = mrui_clampf(fminf((float)screen_width, (float)screen_height) / 420.0f, 0.75f, 1.6f);
    /* Keep a clear gap between the right thumb and the center hotbar. */
    if (screen_width >= 680) layout.scale = fminf(layout.scale, (screen_width*.5f-156)/245);
    else if (screen_width >= 500) layout.scale = fminf(layout.scale, screen_width/694.0f);
    /* Jump and Place stay below the quick slots, also in a frame hardly higher than wide. */
    else layout.scale = fminf(layout.scale, fmaxf(.6f, (screen_height-170)/259.0f));
    float s = layout.scale;
    margin = 20.0f * layout.scale;
    layout.radius = 40.0f * layout.scale;
    layout.jump_radius = layout.radius * 1.05f;
    layout.small_radius = layout.radius * 0.8f;     /* dash, heal and build */
    layout.stick_radius = 61*s;
    layout.move = vector2_make((screen_width<500 ? 90 : 100)*s,screen_height-90*s);
    layout.jump = vector2_make((float)screen_width - margin - layout.jump_radius, (float)screen_height - margin - layout.jump_radius);
    layout.mine = vector2_make(screen_width-178*s,screen_height-90*s);
    /* The right thumb reaches Dash and Build from AIM, the left one reaches Heal from MOVE. */
    layout.dash = vector2_make(screen_width-56*s,screen_height-160*s);
    layout.place = vector2_make(screen_width-190*s,screen_height-201*s);
    layout.heal = vector2_make(60*s,screen_height-200*s);
    if (screen_width < 500)
    {
        layout.heal.y = screen_height-208*s;
        layout.mine.x = screen_width-90*s;
        layout.jump.y = screen_height-208*s;
        layout.dash = vector2_make(screen_width-154*s,screen_height-212*s);
        layout.place = vector2_make((layout.move.x+layout.mine.x)*.5f,screen_height-82*s);
    }
    return layout;
}

/* The hotbar sits at the bottom center, or above the touch buttons on a touch screen. */
static Rectangle hotbar_slot_rect(uint32 slot, int screen_width, int screen_height, int touch_mode)
{
    float slot_size = 48.0f, gap = 8.0f, x, y;
    if (touch_mode)
    {
        TouchLayout layout = touch_layout_make(screen_width, screen_height);
        slot_size = fmaxf(44,44.0f * layout.scale);
        gap = 8.0f * layout.scale;
        if (screen_width>=500 && screen_width<680)
        {
            float middle = (layout.move.x+layout.mine.x)*.5f;
            x = middle - ((slot_size+gap)*HOTBAR_COUNT-gap)*.5f;
            return rectangle_make(x+slot*(slot_size+gap),screen_height-slot_size-12,slot_size,slot_size);
        }
        /* Leave the tiles directly below the player's feet tappable. */
        y = screen_width >= 680 ? screen_height - slot_size - 60 : 124;
    }
    else
    {
        y = (float)screen_height - slot_size - 34.0f;
    }
    x = (float)screen_width * 0.5f - (slot_size + gap) * (float)HOTBAR_COUNT * 0.5f;
    return rectangle_make(x + (float)slot * (slot_size + gap), y, slot_size, slot_size);
}

/* The bottom edge of the aim ray can pass behind the quick slots. Building needs their counts. */
static int quick_slots_hidden(const GameState *game, Vector2 aim, int w, int h)
{
    return game->touch_mode && !game->run->touch_place && aim.y > .45f && h < 570 && w >= 500;
}

/* Where the number of players is shown. */
static Vector2 network_plaque_at(int w, int h, int touch_mode)
{
    int compact = w < 840 || h < 540;
    float y = compact ? 69 : 103;
    if (touch_mode && w < 680) y = w < 500 ? 172 : 119;
    return vector2_make(compact ? 8 : 18, y);
}

/* Opens the text field. */
static Rectangle talk_button(int w, int h)
{
    /* Right of Map, Mute and the notes. On narrow landscape screens the notes are elsewhere. */
    if (view_buttons_short(w,h)) return rectangle_make(8,124,fminf(44,w*.5f-112),44);
    if (w >= 500 && w < 680) return rectangle_make(104,74,48,44);
    return rectangle_make(152,w < 500 ? 196 : w < 840 || h < 540 ? 93 : 127,48,44);
}

/* Lines of players out of sight: clear of the buttons, the left thumb and gains_draw. */
static Vector2 talk_list_at(int w, int h, int touch_mode)
{
    Vector2 at = network_plaque_at(w,h,touch_mode);
    if (!touch_mode) return vector2_make(at.x,w < 840 || h < 540 ? 170 : 230);
    if (w < 680 && h < 660) return vector2_make(w < 500 ? 8 : 208,h/2+24);      /* under the miner, never over it */
    if (w < 500) return vector2_make(8,246);
    if (w < 680) return vector2_make(256,122);
    return w < 840 || h < 540 ? vector2_make(208,72) : vector2_make(18,178);
}

typedef struct {
    uint32  held;            /* TB_* */
    uint32  pressed;         /* TB_* that went down this frame */
    int     aiming;          /* a touch on the world, not on a button */
    Vector2 aim;             /* its screen position */
    Vector2 move;            /* horizontal speed and vertical thumb travel */
    Vector2 dig;             /* unit direction; zero in the stick's dead zone */
    int     any_new_touch;
} TouchInput;

static void move_stick_read(TouchInput *input, Vector2 delta, float radius, uint32 previous)
{
    /* Clamp outside drags radially onto the stick rim so the stick keeps the
       finger's relative direction instead of saturating both axes to 45 deg.
       Re-arm only after lowering the thumb, so jitter cannot trigger Sky boots. */
    float x = delta.x/radius, y = delta.y/radius;
    float len = sqrtf(x*x + y*y);
    if (len > 1.0f) { x /= len; y /= len; }
    input->move.x = signf(x)*mrui_clampf((fabsf(x)-.16f)/.56f,0,1);
    input->move.y = signf(y)*mrui_clampf((fabsf(y)-.18f)/.60f,0,1);
    input->held |= TB_MOVE;
    if (y < ((previous & TB_RISE) ? -.32f : -.65f)) input->held |= TB_RISE;
}

/* Two quick full pushes of the MOVE stick to the same side dash that way. */
#define FLICK_SECONDS .28f
static int dash_flick(GameState *game, float move_x, float dt)
{
    int side = fabsf(move_x) >= 1 ? (move_x < 0 ? -1 : 1) : 0, dashes = 0;
    game->flick_time = fmaxf(0, game->flick_time - dt);
    if (side && side != game->stick_side)
    {
        dashes = game->flick_time > 0 && side == game->flick_side;
        game->flick_side = (int8)side;
        game->flick_time = dashes ? 0 : FLICK_SECONDS;
        game->stick_side = (int8)side;
    }
    else if (fabsf(move_x) < .35f) game->stick_side = 0;     /* back near the middle: the next push counts */
    return dashes;
}

static Vector2 mine_direction(Vector2 delta, float radius)
{
    if (Vector2Length(delta) < radius*.23f) return vector2_make(0,0);
    /* Make straight shafts and tunnels forgiving without losing diagonal aim. */
    if (fabsf(delta.x) < fabsf(delta.y)*.20f) delta.x = 0;
    if (fabsf(delta.y) < fabsf(delta.x)*.20f) delta.y = 0;
    return Vector2Normalize(delta);
}

static TouchInput touch_input_read(GameState *game, int screen_width, int screen_height, int tap, Vector2 tap_at)
{
    TouchInput input;
    TouchLayout layout = touch_layout_make(screen_width, screen_height);
    int32 i, count = GetTouchPointCount();
    uint32 slot;
    input.held = 0u;
    input.aiming = 0;
    input.aim = vector2_make(0.0f, 0.0f);
    input.move = vector2_make(0,0);
    input.dig = vector2_make(0,0);
    int between_frames = tap && !count;
    /* Latch quick secondary button taps even with a movement thumb held. */
    Vector2 second = vector2_make(0,0);
    int extra = 0;
    uint32 quick = 0;
#if defined(__EMSCRIPTEN__)
    extra = EM_ASM_INT({
        var p = Module.delveSecond;
        if (!p) return 0;
        Module.delveSecond = null;
        HEAPF32[$0 >> 2] = p[0]; HEAPF32[($0 >> 2)+1] = p[1];
        return 1;
    }, &second);
#endif
#if !defined(__EMSCRIPTEN__)
    /* Remember where each active native touch started so dragging past a stick keeps it owned. */
    static struct { int id; uint8 active; Vector2 start; } native_fingers[8];
    for (i = 0; i < (int32)ARRAY_COUNT(native_fingers); i++)
    {
        if (!native_fingers[i].active) continue;
        int still_down = 0;
        for (int32 k = 0; k < count; k++)
            if (GetTouchPointId(k) == native_fingers[i].id) { still_down = 1; break; }
        if (!still_down) native_fingers[i].active = 0;
    }
#endif
    for (i = 0; i < count + between_frames + extra; i++)
    {
        int button_only = i >= count + between_frames;
        Vector2 touch = button_only ? second : between_frames ? tap_at : GetTouchPosition(i);
        Vector2 start = touch;
#if defined(__EMSCRIPTEN__)
        if (i < count)
        {
            int live = EM_ASM_INT({
                var p = Module.delveFingers.get($0 | 0);
                if (!p) return 0;
                var sx = p.w > 0 ? $3 / p.w : 1;
                var sy = p.h > 0 ? $4 / p.h : 1;
                HEAPF32[$1 >> 2] = p.sx * sx;
                HEAPF32[($1 >> 2)+1] = p.sy * sy;
                HEAPF32[$2 >> 2] = p.x * sx;
                HEAPF32[($2 >> 2)+1] = p.y * sy;
                return 1;
            }, GetTouchPointId(i), &start, &touch, screen_width, screen_height);
            if (!live) continue; /* cancelled touch, or a stale point after blur */
        }
#else
        if (i < count)
        {
            int id = GetTouchPointId(i), found = -1, free_slot = -1;
            for (int32 k = 0; k < (int32)ARRAY_COUNT(native_fingers); k++)
            {
                if (native_fingers[k].active && native_fingers[k].id == id) { found = k; break; }
                if (!native_fingers[k].active && free_slot < 0) free_slot = k;
            }
            if (found >= 0) start = native_fingers[found].start;
            else if (free_slot >= 0)
            {
                native_fingers[free_slot].id = id;
                native_fingers[free_slot].active = 1;
                native_fingers[free_slot].start = touch;
            }
        }
#endif
        /* Each contact owns its starting control until release. */
        if (Vector2Distance(start,layout.move) <= layout.stick_radius*1.14f)
        {
            if (button_only) continue;
            if (!(input.held & TB_MOVE) && !between_frames)
                move_stick_read(&input,Vector2Subtract(touch,layout.move),layout.stick_radius,game->touch_held);
            input.held |= TB_MOVE;
            continue;
        }
        if (Vector2Distance(start,layout.mine) <= layout.stick_radius*1.04f)
        {
            if (button_only) continue;
            if (!(input.held & TB_MINE) && !between_frames)
                input.dig = mine_direction(Vector2Subtract(touch,layout.mine),layout.stick_radius);
            input.held |= TB_MINE;
            continue;
        }
        uint32 hit = 0u;
        /* buttons are a little larger than they look, so thumbs don't slip off */
        if (Vector2Distance(start, layout.jump) < layout.jump_radius * 1.2f) hit = TB_JUMP;
        else if (Vector2Distance(start, layout.dash) < layout.small_radius * 1.2f) hit = TB_DASH;
        else if (Vector2Distance(start, layout.heal) < layout.small_radius * 1.2f) hit = TB_DRINK;
        else if (Vector2Distance(start, layout.place) < layout.small_radius * 1.2f) hit = TB_PLACE;
        else if (CheckCollisionPointRec(start, talk_button(screen_width, screen_height))) hit = TB_TALK;
        for (slot = 0; slot < HOTBAR_COUNT && hit == 0u; slot++)
        {
            if (CheckCollisionPointRec(start, hotbar_slot_rect(slot, screen_width, screen_height, 1))) hit = TB_SLOT0 << slot;
        }
        for (int j=0; j<ACTION_BUTTONS && !hit; j++)
            if (CheckCollisionPointRec(start,action_button(j,screen_width,screen_height))) hit = ACTION_BITS[j];
        for (int j=0; j<VIEW_BUTTONS && !hit; j++)
            if (CheckCollisionPointRec(start,view_button(j,screen_width,screen_height))) hit = TB_MAP << j;
        if (button_only) { quick = hit; continue; }
        input.held |= hit;
        if (hit == 0u && !input.aiming)
        {
            input.aiming = 1;
            input.aim = touch;
        }
    }
    input.pressed = (input.held & ~game->touch_held) | (quick & ~input.held);
    /* What nobody can see is not there to press. */
    if (quick_slots_hidden(game, input.dig, screen_width, screen_height)) input.pressed &= ~(TB_SLOT0 * ((1u << HOTBAR_COUNT) - 1u));
    if (dash_flick(game, input.move.x, GetFrameTime())) input.pressed |= TB_DASH;
    input.any_new_touch = tap || ((input.held || input.aiming) && !game->touch_held && !game->touch_held_world);
    game->touch_held = between_frames ? 0u : input.held;
    game->touch_held_world = (uint8)(!between_frames && input.aiming);
    return input;
}

static void touch_button_draw(Vector2 center, float radius, int held, int lit)
{
    DrawCircleV(center, radius, color_make(12, 16, 24, held ? 170 : 110));
    if (lit) DrawCircleV(center, radius - 2.0f, color_make(255, 196, 92, 70));
    DrawRing(center, radius - 2.0f, radius, 0.0f, 360.0f, 40, held ? color_make(255, 220, 150, 230) : color_make(200, 210, 230, 120));
}

static void touch_stick_draw(Vector2 center, float radius, Vector2 direction, int movement, const char *label, Color accent)
{
    int active = Vector2LengthSqr(direction) > 0;
    Color arrow = color_make(236,240,248,220);
    if (Vector2LengthSqr(direction)>1) direction=Vector2Normalize(direction);
    Color brass = color_make(248,188,86,255);
    Color ink = color_make(13,23,42,active ? 210 : 146);
    Vector2 knob = Vector2Add(center, Vector2Scale(direction,radius*.61f));
    DrawCircleV(center,radius,ink);
    DrawRing(center,radius-2,radius,0,360,48,active ? accent : ColorAlpha(brass,.8f));
    for (int i=0; i<8; i++)
    {
        if (movement && i!=0 && i!=4 && i!=6) continue;
        Vector2 axis = vector2_make(cosf(i*PI/4),sinf(i*PI/4));
        Vector2 side = vector2_make(-axis.y,axis.x);
        Vector2 tip = Vector2Add(center,Vector2Scale(axis,radius*.84f));
        Vector2 back = Vector2Add(center,Vector2Scale(axis,radius*.74f));
        if (i%2) DrawCircleV(tip,1.7f,ColorAlpha(arrow,.55f));
        else for (int j=-1;j<=1;j+=2)
            DrawLineEx(tip,Vector2Add(back,Vector2Scale(side,j*radius*.10f)),2,arrow);
    }
    if (movement && !active) mrui_draw_centered_text("JUMP",center.x,center.y-radius*.59f,10,arrow);
    if (active) DrawLineEx(center,knob,5,accent);
    DrawCircleV(knob,radius*.43f,active ? accent : brass);
    DrawCircleV(knob,radius*.43f-2,color_make(25,41,62,255));
    mrui_draw_centered_text(label,knob.x,knob.y, radius>61 ? 14 : 10,active ? accent : brass);
}
static int health_is_low(const GameState *game, const GameConfig *config)
{
    return game->run->mode == GM_PLAYING && game->player->health*10 <= health_limit(game->run,config)*3;
}

static void touch_controls_draw(const GameState *game, const GameConfig *config, int screen_width, int screen_height, Vector2 direction, Vector2 move, int mining)
{
    TouchLayout layout = touch_layout_make(screen_width, screen_height);
    float r = layout.radius * 0.38f;
    Color arrow = color_make(236, 240, 248, 220);
    touch_button_draw(layout.jump, layout.jump_radius, (game->touch_held & (TB_JUMP | TB_RISE)) != 0u, 0);
    {
        /* Dash: a double chevron, and a ring that fills while it cools down. */
        float small = layout.small_radius, left = game->dash_cooldown/1.15f;
        int cooling = left > 0, thirsty = game->run->tonics && health_is_low(game,config);
        Color tint = cooling ? color_make(154,174,192,255) : color_make(140,216,255,255);
        touch_button_draw(layout.dash, small, (game->touch_held & TB_DASH) != 0u, 0);
        for (int i=0; i<2; i++) for (int j=-1; j<=1; j+=2)
        {
            float tip = layout.dash.x + small*(.02f+.36f*i);
            DrawLineEx(vector2_make(tip,layout.dash.y),vector2_make(tip-small*.32f,layout.dash.y+j*small*.36f),3,tint);
        }
        if (cooling) DrawRing(layout.dash,small-3,small,-90,-90+360*(1-left),40,SKYBLUE);
        /* Heal: a heart and how many tonics are left. */
        touch_button_draw(layout.heal, small, (game->touch_held & TB_DRINK) != 0u, 0);
        if (thirsty) DrawRing(layout.heal,small-3,small,0,360,40,TARGET_RED);
        item_icon_draw(game,ITEM_HEART,layout.heal.x-small*.42f,layout.heal.y-small*.62f,small*.84f,game->run->tonics ? 1 : .35f);
        mrui_draw_centered_text(TextFormat("%u",game->run->tonics),layout.heal.x,layout.heal.y+small*.55f,12,game->run->tonics ? WHITE : color_make(130,150,175,255));
    }
    touch_button_draw(layout.place, layout.small_radius, (game->touch_held & TB_PLACE) != 0u, game->run->touch_place);
    for (int i=0; i<ACTION_BUTTONS; i++)
    {
        Rectangle box=action_button(i,screen_width,screen_height);
        int pressed = (game->touch_held & ACTION_BITS[i]) != 0, upgrade = 0;
        DrawRectangleRounded(box,.18f,4,pressed ? color_make(50,76,96,245) : color_make(14,24,44,215));
        for (uint32 item=0; i==1 && item<TONIC; item++) upgrade |= can_forge(game->run,item);
        if (upgrade) DrawRectangleRoundedLinesEx(box,.18f,4,2,GOLD);
        mrui_draw_centered_text(i==0 ? WEAPON_NAMES[game->run->weapon] : "Forge",box.x+box.width*.5f,box.y+box.height*.5f,12,upgrade ? GOLD : WHITE);
    }
    for (int i=0; i<VIEW_BUTTONS; i++)
    {
        Rectangle box = view_button(i,screen_width,screen_height);
        if (box.width <= 0) continue;
        int on = i==0 ? game->show_map : i==1 && config->mute, pressed = game->touch_held & (TB_MAP << i);
        DrawRectangleRounded(box,.18f,4,pressed ? color_make(50,76,96,245) : color_make(14,24,44,215));
        if (on) DrawRectangleRoundedLinesEx(box,.18f,4,2,GOLD);
        mrui_draw_centered_text(i==0 ? "Map" : i==2 ? "?" : on ? "Muted" : "Mute",box.x+box.width*.5f,box.y+22,i==2?20:10,on ? GOLD : WHITE);
    }
    DrawTriangle(vector2_make(layout.jump.x, layout.jump.y - r * 1.1f), vector2_make(layout.jump.x - r * 1.1f, layout.jump.y + r * 0.7f),
                 vector2_make(layout.jump.x + r * 1.1f, layout.jump.y + r * 0.7f), arrow);
    {
        Rectangle box = talk_button(screen_width,screen_height);
        int pressed = (game->touch_held & TB_TALK) != 0;
        DrawRectangleRounded(box,.18f,4,pressed ? color_make(50,76,96,245) : color_make(14,24,44,215));
        mrui_draw_centered_text(network_active(game) ? "Chat" : "Sign",box.x+box.width*.5f,box.y+box.height*.5f,12,WHITE);
    }
    /* build: the block AIM lays while this is lit */
    int building = game->run->touch_place;
    uint32 stock = game->run->inventory[HOTBAR_ITEMS[game->run->hotbar_index]];
    item_icon_draw(game, HOTBAR_ITEMS[game->run->hotbar_index], layout.place.x - r * 0.9f, layout.place.y - r * 0.9f, r * 1.8f, building ? 1.0f : 0.45f);
    if (building) mrui_draw_centered_text(TextFormat("%u",stock), layout.place.x + r, layout.place.y + r, 12, stock ? WHITE : TARGET_RED);
    mrui_draw_centered_text(building ? "BUILDING" : "BUILD", layout.place.x, layout.place.y + layout.small_radius + 9.0f * layout.scale,
                            10, building ? GOLD : WHITE);

    const char *motion = (game->touch_held & TB_RISE) ? "JUMP" :
        fabsf(move.x)>.85f ? "RUN" : move.x!=0 ? "WALK" : "MOVE";
    touch_stick_draw(layout.move,layout.stick_radius,move,1,motion,color_make(102,202,255,255));
    int fighting = game->stick_enemy >= 0;
    const char *label = mining ? "MINE" : "AIM";
    if (fighting) label = game->stick_weapon == BOW ? "BOW" : game->stick_weapon == PRISM ? "ROD" : "HIT";
    Color accent = fighting ? TARGET_RED : color_make(103,240,199,255);
    if (building)
    {
        label = stock ? "BUILD" : "EMPTY";
        accent = stock ? GOLD : TARGET_RED;
    }
    touch_stick_draw(layout.mine,layout.stick_radius,direction,0,label,accent);
}


/* ---- HUD ---- */

static const char *const FLOOR_NAMES[] = {
    "The Shallows", "Rootdeep", "The Hollow", "Glimmer Veins", "The Undercroft", "Ember Halls", "The Abyss",
};

#include "interface.h"

/* ============================================================================
 * 8. Marshal UI glue
 * ============================================================================ */

static const char *const GROUP_PLAYER[] = { "move_speed", "jump_speed", "gravity", "max_health", "reach", "mine_speed", "player_color" };
static const char *const GROUP_WORLD[]  = { "world_seed", "cave_density", "ore_density", "surface_roughness", "tree_density" };
static const char *const GROUP_ENEMY[]  = { "difficulty", "enemy_spawn_rate", "enemy_speed", "enemy_cap" };
static const char *const GROUP_VIEW[]   = { "light_radius", "lighting", "sky_color", "camera_zoom", "show_debug" };

static const char *const GROUP_AUDIO[] = { "music_volume", "sfx_volume", "mute" };

enum { GROUP_INDEX_PLAYER, GROUP_INDEX_WORLD, GROUP_INDEX_ENEMY, GROUP_INDEX_VIEW, GROUP_INDEX_NETWORK, GROUP_INDEX_AUDIO };
static const char *const GROUP_NETWORK[] = { "predict_moves", "smooth_guests", "player_tags", "show_chat", "show_debug" };

static const MarshalUiContextGroup APP_GROUPS[] = {
    { "PLAYER", GROUP_PLAYER, ARRAY_COUNT(GROUP_PLAYER) },
    { "WORLD",  GROUP_WORLD,  ARRAY_COUNT(GROUP_WORLD) },
    { "ENEMY",  GROUP_ENEMY,  ARRAY_COUNT(GROUP_ENEMY) },
    { "VIEW",   GROUP_VIEW,   ARRAY_COUNT(GROUP_VIEW) },
    { "NETWORK", GROUP_NETWORK, ARRAY_COUNT(GROUP_NETWORK) },
    { "AUDIO",  GROUP_AUDIO,  ARRAY_COUNT(GROUP_AUDIO) },
};


/* Ctrl+Right-Click target, innermost first: player, enemy, ground, sky. */
static int app_hit_test(Vector2 mouse, void *user)
{
    const GameState *game = (const GameState *)user;
    Vector2 world = GetScreenToWorld2D(mouse, game->camera);
    float x = world.x / TILE_PIXELS, y = world.y / TILE_PIXELS;
    int32 tile_x = (int32)floorf(x), tile_y = (int32)floorf(y);
    uint32 i;

    int compact = GetScreenWidth()<840 || GetScreenHeight()<540;
    if (point_in_box(mouse.x,mouse.y,compact?8:18,compact?8:18,compact?172:256,compact?60:83)) return GROUP_INDEX_AUDIO;
    if (network_active(game))
    {
        if (point_in_box(mouse.x,mouse.y,compact?8:18,compact?69:103,128,20)) return GROUP_INDEX_NETWORK;
        for (i = 0; i < DELVE_PLAYERS; i++)
        {
            const Guest *g = &game->net.frame.guests[i];
            if (i != game->net.local && g->id && point_in_box(x,y,g->body.x-0.2f,g->body.y-0.2f,
                    g->body.width+0.4f,g->body.height+0.4f)) return GROUP_INDEX_NETWORK;
        }
        if (game->net.local) return GROUP_INDEX_VIEW;
    }
    if (point_in_box(x, y, game->player->x - 0.3f, game->player->y - 0.3f, game->player->width + 0.6f, game->player->height + 0.6f))
        return GROUP_INDEX_PLAYER;
    for (i = 0; i < game->run->enemy_count; i++)
    {
        const Enemy *enemy = &game->enemies[i];
        if (point_in_box(x, y, enemy->x, enemy->y, enemy->width, enemy->height)) return GROUP_INDEX_ENEMY;
    }
    if (world_tile_get(game, tile_x, tile_y) != TK_AIR) return GROUP_INDEX_WORLD;
    if (tile_x >= 0 && tile_x < WORLD_WIDTH && tile_y > game->surface_y[tile_x]) return GROUP_INDEX_WORLD;
    return GROUP_INDEX_VIEW;
}

/* Writes to <file>.tmp then renames, so a crash never leaves a torn config. */
static void config_autosave(MarshalHandleHeader *h, MarshalUiState *ui)
{
    char config_path[512], temporary_path[520];
    int ok;
    snprintf(config_path, sizeof(config_path), "%s%s", GetApplicationDirectory(), ui->config_filename);
    snprintf(temporary_path, sizeof(temporary_path), "%s.tmp", config_path);
    ok = marshal_handle_write_to_file(h, temporary_path) ? 1 : 0;
    if (ok && rename(temporary_path, config_path) != 0) ok = marshal_handle_write_to_file(h, config_path) ? 1 : 0;
    if (!ok) mrui_set_status(ui, "Config autosave failed");
}

/* Bret Victor-style handles: drag the thing on screen, the Marshal value follows. */
/* Writes to the handle and to this frame's config, so the edit shows immediately. */
static void direct_manipulation_update(GameState *game, MarshalHandleHeader *h, GameConfig *config, Vector2 mouse_tiles, int alt_down)
{
    const Player *player = game->player;
    Vector2 center = player_center(player);
    float dx = mouse_tiles.x - center.x, dy = mouse_tiles.y - center.y;
    float distance = sqrtf(dx * dx + dy * dy);
    float wheel = GetMouseWheelMove();

    if (wheel != 0.0f && !alt_down)
    {
        config->camera_zoom = config_real32_set_clamped(h, "camera_zoom", config->camera_zoom * powf(1.12f, wheel));
    }

    if (alt_down && IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
    {
        if (fabsf(distance - config->light_radius) < 0.9f) game->drag_mode = DM_LIGHT_RADIUS;
        else if (fabsf(dx) < 1.5f && mouse_tiles.y < player->y + player->height) game->drag_mode = DM_JUMP_APEX;
    }
    if (!IsMouseButtonDown(MOUSE_BUTTON_LEFT)) game->drag_mode = DM_NONE;

    switch (game->drag_mode)
    {
        case DM_LIGHT_RADIUS:
        {
            config->light_radius = config_real32_set_clamped(h, "light_radius", distance);
        } break;

        case DM_JUMP_APEX:
        {
            /* the apex of a jump is v^2 / 2g, so v = sqrt(2 g apex) */
            float apex = mrui_clampf(player->y + player->height - mouse_tiles.y, 0.5f, 20.0f);
            config->jump_speed = config_real32_set_clamped(h, "jump_speed", sqrtf(2.0f * config->gravity * apex));
        } break;

        default: break;
    }
}

static void manipulation_handles_draw(const GameState *game, const GameConfig *config, Vector2 mouse_tiles, int alt_down)
{
    Vector2 center_tiles, center;
    int ring_hot;
    Color ring;

    if (!alt_down && !config->show_debug && game->drag_mode == DM_NONE) return;

    center_tiles = player_center(game->player);
    center = Vector2Scale(center_tiles, TILE_PIXELS);
    ring_hot = (game->drag_mode == DM_LIGHT_RADIUS) || fabsf(Vector2Distance(mouse_tiles, center_tiles) - config->light_radius) < 0.9f;
    ring = ring_hot ? ColorAlpha(MRUI_COL_AMBER, 0.9f) : ColorAlpha(MRUI_COL_CYAN, 0.47f);

    DrawRing(center, config->light_radius * TILE_PIXELS - 1.0f, config->light_radius * TILE_PIXELS + 1.0f, 0.0f, 360.0f, 64, ring);
    if (ring_hot)
    {
        DrawText(TextFormat("light %.1f", config->light_radius), (int)(center.x + config->light_radius * TILE_PIXELS + 6.0f), (int)center.y, 10, ring);
    }
    jump_arc_draw(game, config, (game->drag_mode == DM_JUMP_APEX) ? MRUI_COL_AMBER : ColorAlpha(MRUI_COL_CYAN, 0.8f));
}

static void debug_draw(const GameState *game)
{
    uint32 i;
    const Enemy *enemy;
    DrawRectangleLinesEx(rectangle_make(game->player->x * TILE_PIXELS, game->player->y * TILE_PIXELS,
                                        game->player->width * TILE_PIXELS, game->player->height * TILE_PIXELS), 1.0f, GREEN);
    for (i = 0; i < game->run->enemy_count; i++)
    {
        enemy = &game->enemies[i];
        DrawRectangleLinesEx(rectangle_make(enemy->x * TILE_PIXELS, enemy->y * TILE_PIXELS, enemy->width * TILE_PIXELS, enemy->height * TILE_PIXELS),
                             1.0f, RED);
    }
    DrawRectangleLinesEx(rectangle_make((float)game->light_x0 * TILE_PIXELS, (float)game->light_y0 * TILE_PIXELS,
                                        (float)game->light_width * TILE_PIXELS, (float)game->light_height * TILE_PIXELS), 2.0f, YELLOW);
}

/* ============================================================================
 * 9. Saved run (Marshal, in place)
 *
 * The run is never copied to be saved. It is a serialized Marshal handle, and
 * the game reads and writes it in place through GameState's pointers (run,
 * player, enemies, pickups, tiles, explored, surface_y).
 *
 * On desktop that memory IS the save file: SAVE_FILE is mapped read-write and
 * shared, so every write the game makes lands in the file's pages in the
 * kernel, which writes them to disk on its own. Killing the game loses
 * nothing. A mapped file has no atomic swap, though: if the machine goes down
 * while the kernel is writing pages back, the file can mix old and new pages.
 * So every save_interval the host's snapshot thread also writes a copy,
 * SNAPSHOT_FILE, atomically (tmp, fsync, rename) with a checksum. On load,
 * a run that was not closed cleanly on an earlier boot comes from the snapshot
 * (at most save_interval old); otherwise the live file is used, which is newest
 * (a crash or kill on the same boot leaves the kernel holding every page).
 * Browsers cannot map files, so there the handle lives in save_buffer and is
 * written out whole every save_interval seconds.
 *
 * The file describes itself (struct names, member names, types), so any
 * Marshal tool can read it. For the game to use it in place, the C structs and
 * Marshal's packed structs must have the same layout: the field tables below
 * mirror the C structs, and save_bind checks every member's type and offset
 * against the handle (on load and after every hot reload), so a mismatch
 * starts a new run instead of reading garbage. Marshal places allocation data
 * at any byte; small padding allocations, sized by save_layout_create, put
 * every array on an 8-byte boundary.
 *
 * Not in the save: particles, light, art, camera and input; they are rebuilt
 * or settle within a frame.
 * ============================================================================ */

typedef struct {
    const char   *name;
    MarshalTypeID type;
    uint32        vector;
    size_t        offset;
} SaveField;

#define RUN_AT(field)     offsetof(RunState, field)
#define PLAYER_AT(field)  offsetof(Player, field)
#define ENEMY_AT(field)   offsetof(Enemy, field)
#define PICKUP_AT(field)  offsetof(Pickup, field)

/* Read-only tables, one row per C field, in C order. */
static const SaveField SAVE_RUN_FIELDS[] = {
    { "checksum",      MARSHAL_TYPE_UINT64, 1u,         RUN_AT(checksum) },
    { "boot_hash",     MARSHAL_TYPE_UINT64, 1u,         RUN_AT(boot_hash) },
    { "rng_state",     MARSHAL_TYPE_UINT32, 1u,         RUN_AT(rng_state) },
    { "run_seed",      MARSHAL_TYPE_UINT32, 1u,         RUN_AT(run_seed) },
    { "floor",         MARSHAL_TYPE_UINT32, 1u,         RUN_AT(floor) },
    { "gold",          MARSHAL_TYPE_UINT32, 1u,         RUN_AT(gold) },
    { "kills",         MARSHAL_TYPE_UINT32, 1u,         RUN_AT(kills) },
    { "best_score",    MARSHAL_TYPE_UINT32, 1u,         RUN_AT(best_score) },
    { "hotbar_index",  MARSHAL_TYPE_UINT32, 1u,         RUN_AT(hotbar_index) },
    { "enemy_count",   MARSHAL_TYPE_UINT32, 1u,         RUN_AT(enemy_count) },
    { "pickup_count",  MARSHAL_TYPE_UINT32, 1u,         RUN_AT(pickup_count) },
    { "inventory",     MARSHAL_TYPE_UINT32, ITEM_COUNT, RUN_AT(inventory) },
    { "portal_x",      MARSHAL_TYPE_INT32,  1u,         RUN_AT(portal_x) },
    { "portal_y",      MARSHAL_TYPE_INT32,  1u,         RUN_AT(portal_y) },
    { "mine_x",        MARSHAL_TYPE_INT32,  1u,         RUN_AT(mine_x) },
    { "mine_y",        MARSHAL_TYPE_INT32,  1u,         RUN_AT(mine_y) },
    { "run_time",      MARSHAL_TYPE_REAL32, 1u,         RUN_AT(run_time) },
    { "spawn_timer",   MARSHAL_TYPE_REAL32, 1u,         RUN_AT(spawn_timer) },
    { "portal_flash",  MARSHAL_TYPE_REAL32, 1u,         RUN_AT(portal_flash) },
    { "mine_progress", MARSHAL_TYPE_REAL32, 1u,         RUN_AT(mine_progress) },
    { "mode",          MARSHAL_TYPE_UINT8,  1u,         RUN_AT(mode) },
    { "show_help",     MARSHAL_TYPE_UINT8,  1u,         RUN_AT(show_help) },
    { "touch_place",   MARSHAL_TYPE_UINT8,  1u,         RUN_AT(touch_place) },
    { "clean_exit",    MARSHAL_TYPE_UINT8,  1u,         RUN_AT(clean_exit) },
    { "frame_open",    MARSHAL_TYPE_UINT8,  1u,         RUN_AT(frame_open) },
    { "reserved",      MARSHAL_TYPE_UINT8,  3u,         RUN_AT(reserved) },
    { "level",            MARSHAL_TYPE_UINT32, 1u,         RUN_AT(level) },
    { "xp",               MARSHAL_TYPE_UINT32, 1u,         RUN_AT(xp) },
    { "seals",            MARSHAL_TYPE_UINT32, 1u,         RUN_AT(seals) },
    { "weapon",           MARSHAL_TYPE_UINT32, 1u,         RUN_AT(weapon) },
    { "gear",             MARSHAL_TYPE_UINT32, 1u,         RUN_AT(gear) },
    { "tonics",           MARSHAL_TYPE_UINT32, 1u,         RUN_AT(tonics) },
    { "wardens",          MARSHAL_TYPE_UINT32, 1u,         RUN_AT(wardens) },
};

static const SaveField SAVE_PLAYER_FIELDS[] = {
    { "x",                  MARSHAL_TYPE_REAL32, 1u, PLAYER_AT(x) },
    { "y",                  MARSHAL_TYPE_REAL32, 1u, PLAYER_AT(y) },
    { "vx",                 MARSHAL_TYPE_REAL32, 1u, PLAYER_AT(vx) },
    { "vy",                 MARSHAL_TYPE_REAL32, 1u, PLAYER_AT(vy) },
    { "width",              MARSHAL_TYPE_REAL32, 1u, PLAYER_AT(width) },
    { "height",             MARSHAL_TYPE_REAL32, 1u, PLAYER_AT(height) },
    { "health",             MARSHAL_TYPE_INT32,  1u, PLAYER_AT(health) },
    { "invulnerable_timer", MARSHAL_TYPE_REAL32, 1u, PLAYER_AT(invulnerable_timer) },
    { "attack_cooldown",    MARSHAL_TYPE_REAL32, 1u, PLAYER_AT(attack_cooldown) },
    { "swing_timer",        MARSHAL_TYPE_REAL32, 1u, PLAYER_AT(swing_timer) },
    { "swing_angle",        MARSHAL_TYPE_REAL32, 1u, PLAYER_AT(swing_angle) },
    { "coyote_timer",       MARSHAL_TYPE_REAL32, 1u, PLAYER_AT(coyote_timer) },
    { "jump_buffer_timer",  MARSHAL_TYPE_REAL32, 1u, PLAYER_AT(jump_buffer_timer) },
    { "squash",             MARSHAL_TYPE_REAL32, 1u, PLAYER_AT(squash) },
    { "walk_phase",         MARSHAL_TYPE_REAL32, 1u, PLAYER_AT(walk_phase) },
    { "on_ground",          MARSHAL_TYPE_UINT8,  1u, PLAYER_AT(on_ground) },
    { "facing_left",        MARSHAL_TYPE_UINT8,  1u, PLAYER_AT(facing_left) },
    { "reserved",           MARSHAL_TYPE_UINT8,  2u, PLAYER_AT(reserved) },
};

static const SaveField SAVE_ENEMY_FIELDS[] = {
    { "x",          MARSHAL_TYPE_REAL32, 1u, ENEMY_AT(x) },
    { "y",          MARSHAL_TYPE_REAL32, 1u, ENEMY_AT(y) },
    { "vx",         MARSHAL_TYPE_REAL32, 1u, ENEMY_AT(vx) },
    { "vy",         MARSHAL_TYPE_REAL32, 1u, ENEMY_AT(vy) },
    { "width",      MARSHAL_TYPE_REAL32, 1u, ENEMY_AT(width) },
    { "height",     MARSHAL_TYPE_REAL32, 1u, ENEMY_AT(height) },
    { "health",     MARSHAL_TYPE_INT32,  1u, ENEMY_AT(health) },
    { "hop_timer",  MARSHAL_TYPE_REAL32, 1u, ENEMY_AT(hop_timer) },
    { "hurt_timer", MARSHAL_TYPE_REAL32, 1u, ENEMY_AT(hurt_timer) },
    { "phase",      MARSHAL_TYPE_REAL32, 1u, ENEMY_AT(phase) },
    { "kind",       MARSHAL_TYPE_UINT8,  1u, ENEMY_AT(kind) },
    { "on_ground",  MARSHAL_TYPE_UINT8,  1u, ENEMY_AT(on_ground) },
    { "reserved",   MARSHAL_TYPE_UINT8,  2u, ENEMY_AT(reserved) },
};

static const SaveField SAVE_PICKUP_FIELDS[] = {
    { "x",        MARSHAL_TYPE_REAL32, 1u, PICKUP_AT(x) },
    { "y",        MARSHAL_TYPE_REAL32, 1u, PICKUP_AT(y) },
    { "vx",       MARSHAL_TYPE_REAL32, 1u, PICKUP_AT(vx) },
    { "vy",       MARSHAL_TYPE_REAL32, 1u, PICKUP_AT(vy) },
    { "age",      MARSHAL_TYPE_REAL32, 1u, PICKUP_AT(age) },
    { "item",     MARSHAL_TYPE_UINT8,  1u, PICKUP_AT(item) },
    { "reserved", MARSHAL_TYPE_UINT8,  3u, PICKUP_AT(reserved) },
};

typedef struct {
    const char      *name;
    const char      *comment;
    const SaveField *fields;
    uint32           field_count;
} SaveStruct;

enum { SS_RUN, SS_PLAYER, SS_ENEMY, SS_PICKUP, SS_COUNT };

static const SaveStruct SAVE_STRUCTS[SS_COUNT] = {
    { "Run",    "Score, floor, inventory and timers of the run", SAVE_RUN_FIELDS,    ARRAY_COUNT(SAVE_RUN_FIELDS) },
    { "Player", "The player",                                    SAVE_PLAYER_FIELDS, ARRAY_COUNT(SAVE_PLAYER_FIELDS) },
    { "Enemy",  "One enemy; enemies[0, run.enemy_count) are alive", SAVE_ENEMY_FIELDS, ARRAY_COUNT(SAVE_ENEMY_FIELDS) },
    { "Pickup", "One item on the ground",                        SAVE_PICKUP_FIELDS, ARRAY_COUNT(SAVE_PICKUP_FIELDS) },
};

typedef struct {
    const char   *name;
    uint32        struct_index;     /* SS_*, or SS_COUNT for an array of numbers */
    MarshalTypeID number_type;      /* when struct_index == SS_COUNT */
    uint32        element_size;
    uint32        count;
} SaveArray;

enum { SA_RUN, SA_PLAYER, SA_ENEMIES, SA_PICKUPS, SA_SURFACE_Y, SA_TILES, SA_EXPLORED, SA_COUNT };

/* Each is a root pointer member of the save handle, in this order. */
static const SaveArray SAVE_ARRAYS[SA_COUNT] = {
    { "run",       SS_RUN,    0,                  sizeof(RunState), 1u },
    { "player",    SS_PLAYER, 0,                  sizeof(Player),   1u },
    { "enemies",   SS_ENEMY,  0,                  sizeof(Enemy),    ENEMY_MAX },
    { "pickups",   SS_PICKUP, 0,                  sizeof(Pickup),   PICKUP_MAX },
    { "surface_y", SS_COUNT,  MARSHAL_TYPE_INT32, 4u,               WORLD_WIDTH },
    { "tiles",     SS_COUNT,  MARSHAL_TYPE_UINT8, 1u,               WORLD_WIDTH * WORLD_HEIGHT },
    { "explored",  SS_COUNT,  MARSHAL_TYPE_UINT8, 1u,               WORLD_WIDTH * WORLD_HEIGHT },
};

static void save_path_make(char *buffer, size_t size, const char *file_name, const char *suffix)
{
#if defined(__EMSCRIPTEN__)
    snprintf(buffer, size, "/save/%s%s", file_name, suffix);   /* IndexedDB-backed, mounted by web_main.c */
#else
    snprintf(buffer, size, "%s%s%s", GetApplicationDirectory(), file_name, suffix);
#endif
}

/* Identifies this boot of the machine (Linux), so a run that was never closed
   cleanly tells "the game crashed" (same boot: the kernel still had every page)
   from "the machine went down" (new boot: the save file may be torn). 0 = unknown. */
static uint64 save_boot_hash(void)
{
    uint8 text[64];
    size_t length = 0;
    FILE *file = fopen("/proc/sys/kernel/random/boot_id", "rb");
    if (file != NULL)
    {
        length = fread(text, 1, sizeof(text), file);
        fclose(file);
    }
    return (length > 0) ? (snapshot_checksum(text, length) | 1u) : 0u;
}

static void save_member_make(MarshalStructMember *member, MarshalTypeID type, uint32 vector, const char *name)
{
    member->type = type;
    member->has_range = FALSE;
    member->has_default = FALSE;
    member->unit = MARSHAL_MEMBER_UNIT_NONE;
    member->vector = vector;
    member->name = (char *)name;
    member->comment = NULL;
}

/* Points root member `name` at allocation `id`. Not marshal_pointer_root_set_create:
   for an allocation of numbers it gives the member the element type (uint8,
   real32...), which is not a pointer type, so pointer access then fails. */
static int save_pointer_set(MarshalHandleHeader *h, const char *name, MarshalTypeID pointer_type, MarshalAllocationID id)
{
    MarshalStructMember member;
    MarshalAccessReturnCode code;
    save_member_make(&member, pointer_type, 1u, name);
    code = marshal_member_access_pointer(h, (char *)name, MARSHAL_ALLOCATION_ROOT_ID, 0, pointer_type, &id, TRUE, &member);
    return code == MARSHAL_ARC_SUCCESS || code == MARSHAL_ARC_SUCCESS_CREATED;
}

/* Builds an empty (zeroed) save into bytes and returns its size, or 0.
   pads[i] bytes of padding allocation go right before array i. */
static uint64 save_layout_write(uint8 *bytes, uint64 capacity, const uint32 pads[SA_COUNT])
{
    MarshalHandleHeader *h;
    MarshalStructMember *members;
    MarshalTypeID struct_types[SS_COUNT];
    MarshalAllocationID id;
    uint32 i, j, max_fields = 0u;
    uint64 size = 0u;
    char padding_name[64];
    int ok = 1;

    h = marshal_handle_create_root(SAVE_BUFFER_BYTES, "DelveSave", MARSHAL_STRUCT_UNIT_NONE,
                                   "A Delve run in progress. The game works on this data in place and loads it at start.");
    if (h == NULL) return 0u;
    marshal_uint32_root_set_create(h, "save_version", SAVE_VERSION);
    marshal_uint32_root_set_create(h, "world_width", WORLD_WIDTH);
    marshal_uint32_root_set_create(h, "world_height", WORLD_HEIGHT);

    for (i = 0; i < SS_COUNT; i++)
        if (SAVE_STRUCTS[i].field_count > max_fields) max_fields = SAVE_STRUCTS[i].field_count;
    members = (MarshalStructMember *)malloc(sizeof *members * max_fields);
    if (members == NULL) ok = 0;
    for (i = 0; ok && i < SS_COUNT; i++)
    {
        const SaveStruct *save_struct = &SAVE_STRUCTS[i];
        for (j = 0; j < save_struct->field_count; j++)
            save_member_make(&members[j], save_struct->fields[j].type, save_struct->fields[j].vector, save_struct->fields[j].name);
        struct_types[i] = marshal_struct_allocate(h, (char *)save_struct->name, (char *)save_struct->comment, MARSHAL_STRUCT_UNIT_NONE,
                                                  save_struct->field_count, members);
    }
    free(members);

    for (i = 0; ok && i < SA_COUNT; i++)
    {
        const SaveArray *array = &SAVE_ARRAYS[i];
        MarshalTypeID type = (array->struct_index < SS_COUNT) ? struct_types[array->struct_index] : array->number_type;
        snprintf(padding_name, sizeof(padding_name), "padding_%s", array->name);
        ok = marshal_allocation_allocate(h, pads[i], MARSHAL_TYPE_UINT8, &id, NULL, 0, TRUE) != NULL &&
             save_pointer_set(h, padding_name, MARSHAL_TYPE_POINTER_NUMBER, id);
        ok = ok && marshal_allocation_allocate(h, array->count, type, &id, NULL, 0, TRUE) != NULL &&
             save_pointer_set(h, array->name, (array->struct_index < SS_COUNT) ? type : MARSHAL_TYPE_POINTER_NUMBER, id);
    }
    if (ok)
    {
        size = (uint64)marshal_handle_write_buffer_size(h);
        if (size <= capacity) marshal_handle_write_buffer(h, bytes);
        else size = 0u;
    }
    marshal_handle_free(h);
    return size;
}

/* Is this struct in the file laid out like ours? */
static int save_fields_match(MarshalHandleHeader *view, MarshalTypeID type, const SaveField *fields, uint32 field_count)
{
    MarshalTypeID member_type;
    uint32 i, unit, vector;
    size_t offset, struct_size;
    char *comment;
    if (!MARSHAL_TYPE_IS_STRUCT(type)) return 0;
    for (i = 0; i < field_count; i++)
    {
        const SaveField *field = &fields[i];
        if (!marshal_struct_member_lookup_by_name(view, type, (char *)field->name, &member_type, &unit, &vector, &comment,
                                                  NULL, NULL, &offset, &struct_size)) return 0;
        if (member_type != field->type || vector != field->vector || offset != field->offset) return 0;
    }
    return 1;
}

/* Finds every array in a save and checks it against the C layout. Returns
   SA_COUNT when all match, or the first array that does not; *misaligned is
   then its address mod 8 when that is the only problem, else 0. */
static uint32 save_view_find(MarshalHandleHeader *view, uint8 *found[SA_COUNT], uint32 *misaligned)
{
    MarshalAccessReturnCode code;
    MarshalAllocationID id;
    MarshalTypeID type;
    uint32 dimensions[MARSHAL_LIMIT_ALLOCATION_DIMENSIONS_FOLD_MAX];
    uint dimension_count;
    uint32 i;
    size_t size;

    *misaligned = 0u;
    for (i = 0; i < SA_COUNT; i++)
    {
        const SaveArray *array = &SAVE_ARRAYS[i];
        id = marshal_pointer_root_get(view, (char *)array->name, &code);
        if (code != MARSHAL_ARC_SUCCESS || id == MARSHAL_ALLOCATION_NULL) return i;
        found[i] = marshal_allocation_get(view, id, &size, &type, dimensions, &dimension_count);
        /* the size check also pins Marshal's packed struct size to sizeof the C struct */
        if (found[i] == NULL || size != (size_t)array->count * array->element_size) return i;
        if (array->struct_index < SS_COUNT)
        {
            const SaveStruct *save_struct = &SAVE_STRUCTS[array->struct_index];
            if (!save_fields_match(view, type, save_struct->fields, save_struct->field_count)) return i;
        }
        else if (type != array->number_type) return i;
        if (((size_t)found[i] & 7u) != 0u)
        {
            *misaligned = (uint32)((size_t)found[i] & 7u);
            return i;
        }
    }
    return SA_COUNT;
}

/* Points GameState at the save in bytes[0, size): the mapped save file, or
   save_buffer. 0 if it is not a valid save with exactly our layout. */
static int save_bind(GameState *game, uint8 *bytes, uint64 size)
{
    uint8 *found[SA_COUNT];
    uint32 misaligned;
    MarshalHandleHeader *view;

    if (bytes == NULL || size == 0u || size > SAVE_BUFFER_BYTES) return 0;
    view = marshal_handle_create_static(&game->save_view, bytes, (size_t)size, MARSHAL_VL_VERIFY_SILENT);
    if (view == NULL) return 0;
    if (marshal_uint32_root_get(view, "save_version", 0u, NULL) != SAVE_VERSION ||
        marshal_uint32_root_get(view, "world_width", 0u, NULL) != WORLD_WIDTH ||
        marshal_uint32_root_get(view, "world_height", 0u, NULL) != WORLD_HEIGHT) return 0;
    if (save_view_find(view, found, &misaligned) != SA_COUNT) return 0;

    game->run = (RunState *)found[SA_RUN];
    game->player = (Player *)found[SA_PLAYER];
    game->enemies = (Enemy *)found[SA_ENEMIES];
    game->pickups = (Pickup *)found[SA_PICKUPS];
    game->surface_y = (int32 *)found[SA_SURFACE_Y];
    game->tiles = (uint8 (*)[WORLD_WIDTH])found[SA_TILES];
    game->explored = (uint8 (*)[WORLD_WIDTH])found[SA_EXPLORED];
    game->save_bytes = bytes;
    game->save_size = size;
    return 1;
}

/* Drops the current save's mapping (desktop). save_buffer needs nothing. */
static void save_storage_release(GameState *game)
{
#if !defined(__EMSCRIPTEN__)
    if (game->save_bytes != NULL && game->save_bytes != (uint8 *)game->save_buffer) munmap(game->save_bytes, (size_t)game->save_size);
#endif
    game->save_bytes = NULL;
}

#if !defined(__EMSCRIPTEN__)
/* Maps SAVE_FILE read-write and shared: the game's writes go straight into the
   file's pages in the kernel, which writes them to disk on its own. */
static uint8 *save_file_map(uint64 *size)
{
    char path[512];
    struct stat info;
    void *mapping = MAP_FAILED;
    int file;

    save_path_make(path, sizeof(path), SAVE_FILE, "");
    file = open(path, O_RDWR);
    if (file < 0) return NULL;
    if (fstat(file, &info) == 0 && info.st_size > 0 && (uint64)info.st_size <= SAVE_BUFFER_BYTES)
    {
        *size = (uint64)info.st_size;
        mapping = mmap(NULL, (size_t)info.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    }
    close(file);    /* the mapping keeps the file open */
    return (mapping == MAP_FAILED) ? NULL : (uint8 *)mapping;
}

/* Makes bytes the new SAVE_FILE (written to .tmp, renamed over it) and maps it. NULL if that fails. */
static uint8 *save_file_replace(const uint8 *bytes, uint64 size)
{
    char path[512], temporary_path[520];
    uint64 mapped_size = 0u;
    uint8 *mapping = NULL;
    FILE *file;
    int ok;

    save_path_make(path, sizeof(path), SAVE_FILE, "");
    save_path_make(temporary_path, sizeof(temporary_path), SAVE_FILE, ".tmp");
    file = fopen(temporary_path, "wb");
    ok = (file != NULL) && fwrite(bytes, 1, (size_t)size, file) == (size_t)size;
    if (file != NULL) ok = (fclose(file) == 0) && ok;
    if (ok && rename(temporary_path, path) == 0) mapping = save_file_map(&mapped_size);
    if (mapping != NULL && mapped_size != size)
    {
        munmap(mapping, (size_t)mapped_size);
        mapping = NULL;
    }
    return mapping;
}
#endif

/* Lays out an empty save with every array 8-byte aligned and binds it.
   Padding is grown one array at a time until all line up; the allocation
   headers do not change size, so this settles in a few passes. On desktop the
   layout becomes the new SAVE_FILE and is mapped. */
static int save_layout_create(GameState *game, int transient)
{
    uint32 pads[SA_COUNT], pass, i, bad, misaligned;
    uint8 *found[SA_COUNT];
    uint8 *bytes = (uint8 *)game->save_buffer;
    uint64 size = 0u;

    for (i = 0; i < SA_COUNT; i++) pads[i] = 1u;
    for (pass = 0; pass < 8u * SA_COUNT; pass++)
    {
        size = save_layout_write(bytes, SAVE_BUFFER_BYTES, pads);
        if (size == 0u || marshal_handle_create_static(&game->save_view, bytes, (size_t)size, MARSHAL_VL_VERIFY_SILENT) == NULL) return 0;
        bad = save_view_find(&game->save_view, found, &misaligned);
        if (bad == SA_COUNT) break;
        if (misaligned == 0u) return 0;          /* our own layout does not match our structs: a table is wrong */
        pads[bad] += 8u - misaligned;
    }
    if (pass == 8u * SA_COUNT) return 0;

    save_storage_release(game);
    if (transient) return save_bind(game, bytes, size);
#if !defined(__EMSCRIPTEN__)
    {
        uint8 *mapping = save_file_replace(bytes, size);
        if (mapping != NULL) bytes = mapping;
        else fprintf(stderr, "[save] could not create %s: this run is kept in memory only\n", SAVE_FILE);
    }
#endif
    return save_bind(game, bytes, size);
}

/* The frame's changes to the run sit between these two stores. The game writes
   straight into the mapped file, so a crash between them (a bug in the update,
   kill -9 mid-simulation) leaves the file holding half a frame; frame_open says
   so, and the next start takes the snapshot instead, which is always taken
   between frames. A crash anywhere else (drawing, waiting for vsync, which is
   most of a frame) leaves a whole frame in the file.
   The empty asm keeps the compiler from moving stores across the flag: the
   CPU itself retires stores in program order, and once the process dies the
   kernel holds exactly the stores that retired. Explored-tile bits are written
   by the lighting after the flag closes: they only ever go from 0 to 1, so a
   partial set is harmless. */
static void save_frame_open(GameState *game)
{
    game->run->frame_open = 1;
    __asm__ __volatile__("" ::: "memory");
}

static void save_frame_close(GameState *game)
{
    __asm__ __volatile__("" ::: "memory");
    game->run->frame_open = 0;
}

static void game_signs_write(GameState *game)
{
    char path[512], temporary_path[520];
    uint32 serial = signs_serial(&game->talk);
    SignsFile kept;
    FILE *file;
    int ok;
    if (serial == game->signs_saved) return;
    signs_pack(&kept, &game->talk, game->run->run_seed, game->run->floor);
    save_path_make(path, sizeof(path), SAVE_FILE, ".signs");
    save_path_make(temporary_path, sizeof(temporary_path), SAVE_FILE, ".signs.tmp");
    file = fopen(temporary_path, "wb");
    ok = (file != NULL) && fwrite(&kept, sizeof kept, 1, file) == 1;
    if (file != NULL) ok = (fclose(file) == 0) && ok;
    if (ok && rename(temporary_path, path) == 0) game->signs_saved = serial;
}

/* Desktop: the save is the mapped file, so nothing is copied to save it. Every
   save_interval this hints the kernel to write dirty pages, and hands a copy to
   the host's snapshot thread, which writes SNAPSHOT_FILE atomically: the
   fallback when the machine goes down mid-writeback and SAVE_FILE may be torn.
   On exit (finish) it marks the run closed cleanly and waits for the disk.
   Browsers: no mapping, so save_buffer is written to the IndexedDB-backed file. */
static void game_save_write(GameState *game, AppState *state, int finish)
{
    double start = GetTime();
    game_signs_write(game);
#if !defined(__EMSCRIPTEN__)
    char path[512];
    if (game->save_bytes == NULL) return;
    if (finish)
    {
        game->run->clean_exit = 1;
        if (game->save_bytes != (uint8 *)game->save_buffer) msync(game->save_bytes, (size_t)game->save_size, MS_SYNC);
        return;
    }
    if (game->save_bytes != (uint8 *)game->save_buffer) msync(game->save_bytes, (size_t)game->save_size, MS_ASYNC);
    if (state->snapshot_write != NULL)
    {
        save_path_make(path, sizeof(path), SNAPSHOT_FILE, "");
        state->snapshot_write(path, game->save_bytes, game->save_size, (uint64)((uint8 *)&game->run->checksum - game->save_bytes));
    }
#else
    char path[512], temporary_path[520];
    FILE *file;
    int ok;

    (void)finish;
    save_path_make(path, sizeof(path), SAVE_FILE, "");
    save_path_make(temporary_path, sizeof(temporary_path), SAVE_FILE, ".tmp");
    file = fopen(temporary_path, "wb");
    ok = (file != NULL) && fwrite(game->save_bytes, 1, (size_t)game->save_size, file) == (size_t)game->save_size;
    if (file != NULL) ok = (fclose(file) == 0) && ok;
    if (!ok || rename(temporary_path, path) != 0)
    {
        mrui_set_status(&state->ui, "Saving the run failed");
        return;
    }
    /* push the file to IndexedDB; skip if the previous push is still running */
    EM_ASM(if (!Module.delveSyncing) { Module.delveSyncing = 1; FS.syncfs(false, function () { Module.delveSyncing = 0; }); });
#endif
    game->save_milliseconds = (float)((GetTime() - start) * 1000.0);
}

typedef enum {
    SAVE_SOURCE_NONE,        /* no usable save: start a new run */
    SAVE_SOURCE_LIVE,        /* SAVE_FILE, as the game left it */
    SAVE_SOURCE_SNAPSHOT     /* SNAPSHOT_FILE: SAVE_FILE was not closed cleanly before a restart */
} SaveSource;

#if !defined(__EMSCRIPTEN__)
/* Reads SNAPSHOT_FILE into save_buffer and binds it there. 0 unless its
   checksum matches and it has our layout. */
static int save_snapshot_read(GameState *game)
{
    char path[512];
    FILE *file;
    long length;
    size_t read = 0;
    uint64 stored;

    save_path_make(path, sizeof(path), SNAPSHOT_FILE, "");
    file = fopen(path, "rb");
    if (file == NULL) return 0;
    length = (fseek(file, 0, SEEK_END) == 0) ? ftell(file) : -1;
    if (length > 0 && (unsigned long)length <= SAVE_BUFFER_BYTES && fseek(file, 0, SEEK_SET) == 0)
        read = fread(game->save_buffer, 1, (size_t)length, file);
    fclose(file);
    if (length <= 0 || read != (size_t)length || !save_bind(game, (uint8 *)game->save_buffer, (uint64)length)) return 0;
    stored = game->run->checksum;
    game->run->checksum = 0u;
    return snapshot_checksum((const uint8 *)game->save_buffer, (uint64)length) == stored;
}
#endif

/* Opens the saved run. Desktop: maps SAVE_FILE, unless the game crashed in the
   middle of changing it (frame_open), or it was not closed cleanly and the
   machine has restarted since; then the last snapshot replaces it (the snapshot
   is at most save_interval old, the file half a frame or torn). Browsers:
   reads it into save_buffer. */
static SaveSource game_save_load(GameState *game)
{
    SaveSource source = SAVE_SOURCE_LIVE;
    uint64 boot_hash = save_boot_hash();
    uint32 i;

#if !defined(__EMSCRIPTEN__)
    uint64 live_size = 0u;
    uint8 *live = save_file_map(&live_size);
    int live_ok = (live != NULL) && save_bind(game, live, live_size);
    int trusted = live_ok && !game->run->frame_open &&
                  (game->run->clean_exit || boot_hash == 0u || game->run->boot_hash == boot_hash);

    if (live != NULL && !live_ok)
    {
        munmap(live, (size_t)live_size);
        live = NULL;
    }
    if (!trusted)
    {
        if (save_snapshot_read(game))
        {
            uint8 *mapping;
            if (live != NULL) munmap(live, (size_t)live_size);
            mapping = save_file_replace((const uint8 *)game->save_buffer, game->save_size);
            if (mapping != NULL && !save_bind(game, mapping, game->save_size)) munmap(mapping, (size_t)game->save_size);
            source = SAVE_SOURCE_SNAPSHOT;   /* bound to the new mapping, or else to save_buffer */
        }
        else if (live_ok) save_bind(game, live, live_size);   /* no good snapshot: the file is the best there is */
        else return SAVE_SOURCE_NONE;
    }
#else
    {
        char path[512];
        FILE *file;
        long length;
        size_t read = 0;
        save_path_make(path, sizeof(path), SAVE_FILE, "");
        file = fopen(path, "rb");
        if (file == NULL) return SAVE_SOURCE_NONE;
        length = (fseek(file, 0, SEEK_END) == 0) ? ftell(file) : -1;
        if (length > 0 && (unsigned long)length <= SAVE_BUFFER_BYTES && fseek(file, 0, SEEK_SET) == 0)
            read = fread(game->save_buffer, 1, (size_t)length, file);
        fclose(file);
        if (length <= 0 || read != (size_t)length || !save_bind(game, (uint8 *)game->save_buffer, (uint64)length)) return SAVE_SOURCE_NONE;
    }
#endif

    game->run->boot_hash = boot_hash;
    game->run->clean_exit = 0;
    game->run->frame_open = 0;
    game->run->checksum = 0u;
    /* The data is ours to trust only after these: counts and kinds index tables. */
    if (game->run->enemy_count > ENEMY_MAX) game->run->enemy_count = ENEMY_MAX;
    if (game->run->pickup_count > PICKUP_MAX) game->run->pickup_count = PICKUP_MAX;
    for (i = 0; i < game->run->enemy_count; i++)
        if (game->enemies[i].kind >= EK_COUNT) game->enemies[i].kind = EK_SLIME;
    for (i = 0; i < game->run->pickup_count; i++)
        if (game->pickups[i].item >= ITEM_COUNT) game->pickups[i].item = TK_DIRT;
    if (game->run->level == 0u || game->run->level > LEVEL_CAP) game->run->level = 1u;
    if (game->run->xp >= level_cost(game->run)) game->run->xp = 0u;
    if (game->run->weapon >= WEAPON_COUNT) game->run->weapon = BLADE;
    game->run->hotbar_index %= HOTBAR_COUNT;
    if (game->run->floor < 1u) game->run->floor = 1u;
    if (game->run->mode != GM_PLAYING) game->run->mode = GM_DEAD;
    game->run->show_help = 0;
    game->run->portal_x = clamp_int32(game->run->portal_x, 0, WORLD_WIDTH - 2);
    game->run->portal_y = clamp_int32(game->run->portal_y, 0, WORLD_HEIGHT - 3);
    for (i = 0; i < SCARF_POINTS; i++)
        game->scarf[i] = vector2_make(game->player->x + game->player->width * 0.5f, game->player->y + 0.55f + (float)i * 0.25f);
    game->camera.target = Vector2Scale(player_center(game->player), TILE_PIXELS);
    return source;
}

/* A new run in a freshly laid out save. */
static void run_create(GameState *game, const GameConfig *config)
{
    if (!save_layout_create(game, 0))
    {
        /* Our own empty save does not match our structs: a SAVE_* table is out of step with its C struct. */
        fprintf(stderr, "[save] layout check failed: fix the SAVE_*_FIELDS tables in game.c\n");
        abort();
    }
    game->run->rng_state = hash_uint32((uint32)(GetTime() * 1000.0) ^ (uint32)time(NULL)) | 1u;
    game->run->boot_hash = save_boot_hash();
    game->run->clean_exit = 0;
    save_frame_open(game);           /* run_start fills the run; the frame that called us closes it */
    game->run->best_score = 0u;
    game->run->show_help = 0;
    run_start(game, config);
}

/* ============================================================================
 * 10. Hot-reload entry points
 * ============================================================================ */

#if defined(__EMSCRIPTEN__)
#include "browser_stream.h"
#endif
#include "talk.c"
#include "multiplayer.c"

static GameState *game_state_from_app(AppState *state)
{
    return (GameState *)state->game_memory;
}

/* Called once per process. The game itself is set up lazily by app_frame,
   which is the only path that sees both first runs and hot reloads. */
void app_init(AppState *state)
{
#if !defined(__EMSCRIPTEN__)
    if (state->port)
    {
        state->stream = ms_open(state->server,state->port,DELVE_SCHEMA,sizeof(NetFrame),sizeof(Command),state->slots);
        if (!state->stream) { perror("Delve multiplayer"); return; }
        fprintf(stderr,"[net] %s %s:%u (UDP, up to %u players)\n",state->server ? "joining" : "hosting",
                state->server ? state->server : "0.0.0.0",state->port,state->slots);
    }
#else
    if (EM_ASM_INT({return Module.online ? 1 : 0;}))
    {
        state->stream = &browser_stream;
        state->server = "mine";
        EM_ASM({
            Module.delveRxBuf = function () { return HEAPU8.subarray($1, $1 + $2); };
            Module.connectMine($0, $2, $3);
        }, DELVE_SCHEMA, delve_web_rx_buf(), WIRE_MESSAGE_MAX, DELVE_PLAYERS);
    }
#endif
    mrui_init(&state->ui, state->server ? "delve_guest_config.marshal" : CONFIG_FILE);
    state->config = mrui_load_or_create(&state->ui, config_create_default);
}

void app_frame(AppState *state)
{
    GameState *game = game_state_from_app(state);
    MarshalHandleHeader *h = state->config;
    GameConfig config;
    PlayerInput input;
    Vector2 mouse, mouse_world, mouse_tiles, top_left, bottom_right;
    int32 view_x0, view_y0, view_x1, view_y1;
    int screen_width = GetScreenWidth(), screen_height = GetScreenHeight();
    int ui_busy, ui_typing, alt_down, reloaded;
    float dt = fminf(GetFrameTime(), 1.0f / 30.0f);
    float time;
    Camera2D view;
    TouchInput touch;
    int stick_mining = 0, stick_building = 0;
    Vector2 build_at = vector2_make(0,0);

#if !defined(__EMSCRIPTEN__)
    if (state->stream && !ms_compatible(state->stream,DELVE_SCHEMA,sizeof(NetFrame),sizeof(Command)))
    {
        BeginDrawing();
        ClearBackground(BLACK);
        mrui_draw_centered_text("Network layout changed. Restart both builds.",screen_width/2,screen_height/2,20,MRUI_COL_AMBER);
        EndDrawing();
        return;
    }
#endif
    /* First frame (host memory is zeroed) or a reload with a different GameState layout: start fresh. */
    if (game->magic != GAME_MAGIC || game->layout_size != (uint32)sizeof(GameState))
    {
        int had_game = (game->magic != 0u);
        config_ensure_members(h);
        config = config_read(h);
        game_state_init(game, &config);
        log_read(game);          /* a new run starts with what it earned */
        sound_start(&game->sound);
        game->net.stream = state->stream;
        SaveSource source = state->server ? SAVE_SOURCE_NONE : game_save_load(game);
        if (state->server)
        {
            if (!save_layout_create(game, 1)) abort();
            game->title = 0;
            game->run->weapon = BLADE;
            game->run->hotbar_index = 0;
            game->run->show_help = 0;
        }
        else if (source == SAVE_SOURCE_SNAPSHOT)
            mrui_set_status(&state->ui, TextFormat("Recovered run from the last snapshot: floor %u, %u gold", game->run->floor, game->run->gold));
        else if (source == SAVE_SOURCE_LIVE)
            mrui_set_status(&state->ui, TextFormat("Continuing run: floor %u, %u gold", game->run->floor, game->run->gold));
        if (source != SAVE_SOURCE_NONE)
        {
            char path[512];
            save_path_make(path, sizeof(path), SAVE_FILE, ".signs");
            signs_read(&game->talk, path, game->run->run_seed, game->run->floor);
            game->signs_saved = signs_serial(&game->talk);
        }
        else if (!state->server)
        {
            run_create(game, &config);
            if (had_game) mrui_set_status(&state->ui, "Game state layout changed: new run");
        }
        if (state->stream && !state->server && game->run->mode == GM_DEAD) run_start(game, &config);
        /* Snapshot on the first frame: until then the snapshot on disk may be older than the run just opened. */
        game->game_save_timer = config.save_interval;
    }

    /* Every config member exists: re-checked when the handle changes (LOAD) or new code is loaded (new tunables). */
    reloaded = (game->ensured_reload != state->reload_count);
    if (game->ensured_config != h || reloaded)
    {
        config_ensure_members(h);
        game->ensured_config = h;
        game->ensured_reload = state->reload_count;
    }
    config = config_read(h);

    /* New code may lay out Run, Player, Enemy or Pickup differently: check the live save against it. */
    if (reloaded && !save_bind(game, game->save_bytes, game->save_size))
    {
        if (state->server)
        {
            if (!save_layout_create(game,1)) abort();
        }
        else run_create(game, &config);
        mrui_set_status(&state->ui, "Saved run layout changed: new run");
    }

    if (state->stream)
    {
        double now = GetTime();
        ms_poll(state->stream,now);
        if (state->server && !network_receive(game,&config))
        {
            Command idle = {0};
            ms_send(state->stream,&idle);
            BeginDrawing();
            ClearBackground(color_make(14,18,28,255));
            mrui_draw_centered_text(ms_stats(state->stream).full ? "Server full. Retrying..." :
                TextFormat("Joining %s:%u ...",state->server,state->port),
                screen_width/2.0f,screen_height/2.0f,22,MRUI_COL_AMBER);
            EndDrawing();
            return;
        }
#if defined(__EMSCRIPTEN__)
        /* Expose confirmed state only after validation and application. */
        EM_ASM({
            var m = Module.mine;
            m.id = $0; m.count = $1; m.seed = $2; m.seals = $3; m.gear = $4;
            m.x = $5; m.y = $6; m.floor = $7; m.kills = $8; m.touch = $9;
            document.getElementById('join').hidden = true;
        }, game->net.frame.guests[game->net.local].id, game->net.count, game->run->run_seed,
           game->run->seals, game->run->gear, game->net.frame.guests[game->net.local].body.x,
           game->net.frame.guests[game->net.local].body.y, game->run->floor, game->run->kills, game->touch_mode);
        EM_ASM({ Module.mine.said = $0; Module.mine.signs = $1; Module.mine.unshown = $2; }, game->talk.serial, talk_sign_count(&game->talk), game->unshown);
#endif
        if (now-game->net.rate_time >= 1)
        {
            /* A tab in the background hears but draws nothing. Lines from before are old, and whoever said them may be gone. */
            if (now-game->net.rate_time > 3)
            {
                game->heard = game->talk.serial;
                memset(game->line_left,0,sizeof game->line_left);
                memset(game->sent,0,sizeof game->sent);     /* our own may have come and gone meanwhile */
            }
            MsStats stats = ms_stats(state->stream);
            uint64 bytes = state->server ? stats.received_bytes : stats.sent_bytes;
            game->net.rate = (float)((bytes-game->net.last_bytes)/(now-game->net.rate_time)/1000);
            game->net.last_bytes = bytes;
            game->net.rate_time = now;
        }
    }
    /* The floor's own rules. A guest has the physics from the host already. */
    if (!state->server) twist_rules(game->run, &config);
    if (floor_twist(game->run) == TWIST_DARK) config.light_radius *= 0.62f;
    /* From here to save_frame_close the frame changes the run. */
    save_frame_open(game);
    state->sim_time += dt;
    time = state->sim_time;

    ui_busy = (state->ui.active_widget != -1) || (state->ui.active_text_member != -1) || state->ui.pie_open ||
              state->ui.ui_visible || (state->ui.ctx_group_index >= 0) || mrui_is_ctrl_down();
    ui_typing = (state->ui.active_text_member != -1);
    alt_down = !state->server && (IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT));

    /* ---- touch: the first touch switches to on-screen controls (browsers only; desktop raylib fakes touches from the mouse) ---- */
    int web_press = 0;
    Vector2 press_at = GetMousePosition();
#if defined(__EMSCRIPTEN__)
    web_press = EM_ASM_INT({ var press = Module.delvePress; Module.delvePress = 0; return press || 0; });
    if (web_press)
    {
        press_at.x = EM_ASM_INT({return Module.delveX;});
        press_at.y = EM_ASM_INT({return Module.delveY;});
        game->touch_mode = web_press == 2;
    }
    if (GetTouchPointCount() > 0) game->touch_mode = 1;
#endif
    if (game->touch_mode) touch = touch_input_read(game, screen_width, screen_height, web_press == 2, press_at);
    else
    {
        touch.held = 0u;
        touch.pressed = 0u;
        touch.aiming = 0;
        touch.aim = vector2_make(0.0f, 0.0f);
        touch.move = vector2_make(0,0);
        touch.dig = vector2_make(0,0);
        touch.any_new_touch = 0;
    }

    /* ---- camera: small screens zoom out a little so phones see as much of the world ---- */
    game->camera.offset = vector2_make((float)screen_width * 0.5f, (float)screen_height * 0.5f);
    game->camera.zoom = config.camera_zoom * mrui_clampf(fminf((float)screen_width, (float)screen_height) / 600.0f, 0.5f, 1.0f);
    {
        Vector2 target = Vector2Scale(Vector2Add(player_center(game->player), game->net.correction), TILE_PIXELS);
        float follow = 1.0f - expf(-10.0f * dt);
        float half_width = (float)screen_width * 0.5f / game->camera.zoom, half_height = (float)screen_height * 0.5f / game->camera.zoom;
        game->camera.target.x += (target.x - game->camera.target.x) * follow;
        game->camera.target.y += (target.y - game->camera.target.y) * follow;
        game->camera.target.x = mrui_clampf(game->camera.target.x, half_width, (float)WORLD_WIDTH * TILE_PIXELS - half_width);
        game->camera.target.y = mrui_clampf(game->camera.target.y, -40.0f * TILE_PIXELS, (float)WORLD_HEIGHT * TILE_PIXELS - half_height);
    }
    mouse = game->touch_mode ? touch.aim : GetMousePosition();
    mouse_world = GetScreenToWorld2D(mouse, game->camera);
    mouse_tiles = vector2_make(mouse_world.x / TILE_PIXELS, mouse_world.y / TILE_PIXELS);

    /* ---- keys ---- */
    int clicked = game->touch_mode ? touch.any_new_touch : web_press || IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
#if defined(__EMSCRIPTEN__)
    talk_web_update(game, game->touch_mode && !game->title && !game->forge_open && !game->run->show_help && game->run->mode == GM_PLAYING,
                    talk_button(screen_width, screen_height), screen_width, screen_height);
#endif
    int was_modal = game->title || game->talk_open || game->forge_open || game->run->show_help;
    if (game->title)
    {
        if (clicked || IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_SPACE))
        {
            game->title = 0;
            if (game->run->mode == GM_DEAD) run_start(game,&config);
            sound_play(&game->sound, FX_PORTAL);
            state->ui.status_timer = 0;
        }
    }
    else if (game->talk_open) talk_type(game);
    else if (!ui_busy && !ui_typing && game->run->mode == GM_PLAYING)
    {
        if (IsKeyPressed(KEY_ESCAPE))
        {
            /* Esc backs out of a panel, or pauses on the field notes. */
            game->run->show_help = !game->forge_open && !game->run->show_help;
            game->forge_open = 0;
        }
        else if (IsKeyPressed(KEY_C) || (!game->forge_open && (touch.pressed & TB_FORGE)))
        {
            game->notice_time = 0;
            game->forge_open = !game->forge_open;
            game->run->show_help = 0;
        }
        else if (game->forge_open)
            forge_input(game,screen_width,screen_height,clicked ? press_at : mouse,clicked);
        else if (!game->run->show_help && network_active(game) && IsKeyPressed(KEY_T)) talk_open(game, TALK_SAY);
        else if (!game->run->show_help && IsKeyPressed(KEY_G)) talk_open(game, TALK_SIGN);
        else if (IsKeyPressed(KEY_H) || (touch.pressed & TB_NOTES) || (game->run->show_help && clicked)) game->run->show_help = (uint8)((game->run->show_help+1)%HELP_PAGES);
        else if (IsKeyPressed(KEY_L)) game->run->show_help = game->run->show_help == HELP_LOG ? 0 : HELP_LOG;
        else if (IsKeyPressed(KEY_M) || (touch.pressed & TB_MAP)) game->show_map = !game->show_map;
    }
    int paused = was_modal || game->title || game->talk_open || game->forge_open || game->run->show_help;
    if (paused) game->wait_release = 1;
    else if (!IsMouseButtonDown(MOUSE_BUTTON_LEFT) && !touch.aiming && !(touch.held & TB_MINE)) game->wait_release = 0;
    if (!ui_typing && !paused && !ui_busy)
    {
        uint32 slot;
        for (slot = 0; slot < HOTBAR_COUNT; slot++)
        {
            if (IsKeyPressed(KEY_ONE + (int)slot)) game->run->hotbar_index = slot;
        }
        if (IsKeyPressed(KEY_V) || (touch.pressed & TB_MUTE))
        {
            marshal_boolean_root_set(h,"mute",!config.mute);
            announce(game,config.mute ? "Sound on" : "Muted");
        }
        if (!state->server && IsKeyPressed(KEY_F5))
        {
            floor_enter(game, &config);
            mrui_set_status(&state->ui, TextFormat("Regenerated floor %u (seed %u)", game->run->floor, game->run->run_seed));
        }
        if (game->run->mode == GM_DEAD && game->mode_time >= DEAD_PAUSE &&
            (IsKeyPressed(KEY_R) || IsKeyPressed(KEY_ENTER) || (clicked && !game->touch_mode)))
        {
            run_start(game, &config);
            game->wait_release = 1;    /* the click that restarts should not also dig */
        }
    }
    if (game->touch_mode && !paused)
    {
        uint32 slot;
        for (slot = 0; slot < HOTBAR_COUNT; slot++)
        {
            if (!(touch.pressed & (TB_SLOT0 << slot))) continue;
            /* Taking a block is wanting to build with it. The same slot again puts it away. */
            game->run->touch_place = (uint8)!(game->run->touch_place && game->run->hotbar_index == slot);
            game->run->hotbar_index = slot;
        }
        if (touch.pressed & TB_PLACE)
        {
            game->run->touch_place = (uint8)!game->run->touch_place;
            announce(game,game->run->touch_place ? TextFormat("AIM lays %s",TILE_INFO[HOTBAR_ITEMS[game->run->hotbar_index]].name) : "AIM digs and fights");
        }
        if (touch.any_new_touch && game->run->mode == GM_DEAD && game->mode_time >= DEAD_PAUSE) run_start(game, &config);
    }

    /* ---- simulate ---- */
    input.move_x = 0.0f;
    input.jump_pressed = 0;
    input.jump_held = 0;
    if (game->run->mode == GM_PLAYING && !ui_typing)
    {
        if (IsKeyDown(KEY_A) || IsKeyDown(KEY_LEFT)) input.move_x -= 1.0f;
        if (IsKeyDown(KEY_D) || IsKeyDown(KEY_RIGHT)) input.move_x += 1.0f;
        input.jump_pressed = IsKeyPressed(KEY_SPACE) || IsKeyPressed(KEY_W) || IsKeyPressed(KEY_UP);
        input.jump_held = IsKeyDown(KEY_SPACE) || IsKeyDown(KEY_W) || IsKeyDown(KEY_UP);
        if (touch.held & TB_MOVE) input.move_x = touch.move.x;
        if (touch.pressed & (TB_JUMP | TB_RISE)) input.jump_pressed = 1;
        if (touch.held & (TB_JUMP | TB_RISE)) input.jump_held = 1;
        /* Building down while jump stays held climbs: no need to push again for every hop. */
        if ((touch.held & (TB_JUMP | TB_RISE)) && (touch.held & TB_MINE) && game->run->touch_place &&
            build_straight_down(touch.dig) && game->player->on_ground)
        {
            uint8 item = HOTBAR_ITEMS[game->run->hotbar_index];
            if (TILE_INFO[item].solid && game->run->inventory[item]) input.jump_pressed = 1;
        }
    }
    if (!state->stream && game->impact_time > 0) { game->impact_time -= dt; dt *= .3f; }
    game->notice_time -= dt;
    if (paused) dt = 0;
    game->slash_time -= dt;
    if (!(touch.held & TB_MINE) || paused || ui_busy || alt_down || game->wait_release ||
        game->drag_mode != DM_NONE || game->run->mode != GM_PLAYING || IsKeyDown(KEY_F) || IsKeyDown(KEY_S))
        stick_clear(game);
    if (state->stream)
    {
        int active = !paused && !ui_busy && !alt_down && !game->wait_release;
        int use = active && (game->touch_mode ? touch.aiming : IsMouseButtonDown(MOUSE_BUTTON_LEFT));
        int place = game->touch_mode ? game->run->touch_place : IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
        if (active)
        {
            if (IsKeyPressed(KEY_X) || (touch.pressed & TB_DASH)) game->net.pending_actions |= ACT_DASH;
            if (IsKeyPressed(KEY_E) || (touch.pressed & TB_DRINK)) game->net.pending_actions |= ACT_DRINK;
            if (IsKeyPressed(KEY_Q) || (touch.pressed & TB_WEAPON))
            {
                RunState *r = game->run;
                r->weapon = (r->weapon+1) % (r->gear & GEAR(ROD) ? 3 : 2);
                announce(game,WEAPON_NAMES[r->weapon]);
            }
            if (IsKeyDown(KEY_F)) use = NET_FIRE;
            else if (IsKeyDown(KEY_S)) use = NET_DIG_DOWN;
            else if ((touch.held & TB_MINE) && game->run->touch_place)
            {
                /* The host picks the tile, from where the miner really is. */
                Vector2 way = build_aim(game->player,touch.dig);
                stick_clear(game);
                stick_building = build_target(game,game->player,&config,HOTBAR_ITEMS[game->run->hotbar_index],touch.dig,&mouse_tiles);
                build_at = mouse_tiles;
                mouse_tiles = way;
                use = Vector2LengthSqr(touch.dig) > 0 ? NET_BUILD : TOOL_IDLE;
                place = 1;
            }
            else if (touch.held & TB_MINE)
            {
                place = 0;
                stick_mining = stick_update(game,&config,touch.dig,dt,&mouse_tiles);
                use = stick_mining ? TOOL_MINE_ONLY : game->stick_enemy < 0 ? TOOL_IDLE :
                      game->stick_weapon == BOW ? NET_BOW : NET_FIRE;
            }
        }
        if (paused) input = (PlayerInput){0};
        network_step(game,&config,input,mouse_tiles,use,place,fminf(GetFrameTime(),0.1f));
        if (state->server) network_show(game,&config);      /* until this frame is drawn */
    }
    else if (!paused && game->run->mode == GM_PLAYING)
    {
        game->run->run_time += dt;
        RunState *r = game->run;
        if (!ui_busy && !alt_down)
        {
            if (IsKeyPressed(KEY_X) || (touch.pressed & TB_DASH)) dash(game,input.move_x == 0 ? 0 : signf(input.move_x));
            if (IsKeyPressed(KEY_Q) || (touch.pressed & TB_WEAPON))
            {
                r->weapon = (r->weapon+1) % (r->gear & GEAR(ROD) ? 3 : 2);
                announce(game, WEAPON_NAMES[r->weapon]);
            }
            if (IsKeyPressed(KEY_E) || (touch.pressed & TB_DRINK)) drink(game,&config);
        }
        player_update(game, game->player, &config, input, dt);
        if (!ui_busy && !alt_down && !game->wait_release && game->drag_mode == DM_NONE)
        {
            Vector2 origin = player_center(game->player);
            int aim = game->touch_mode ? touch.aiming : IsMouseButtonDown(MOUSE_BUTTON_LEFT);
            int place = game->touch_mode ? r->touch_place : IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
            if (IsKeyDown(KEY_F)) weapon_fire(game,&config,atan2f(mouse_tiles.y-origin.y,mouse_tiles.x-origin.x),r->weapon);
            else if (IsKeyDown(KEY_S))
            {
                dig_down(game,&config,dt);
            }
            else if ((touch.held & TB_MINE) && r->touch_place)
            {
                stick_clear(game);
                stick_building = build_update(game,&config,touch.dig,dt,&build_at);
            }
            else if (touch.held & TB_MINE)
            {
                stick_mining = stick_update(game,&config,touch.dig,dt,&mouse_tiles);
            }
            else local_tool_update(game, &config, mouse_tiles, aim, place, dt);
        }
        bolts_update(game, dt);
        if (game->run->mode == GM_PLAYING && player_touches_portal(game,game->player))
        {
            sound_play(&game->sound, FX_PORTAL);
            game->run->floor++;
            player_heal(game->player, 3, health_limit(game->run, &config));
            floor_enter(game, &config);
            game->run->portal_flash = 1.0f;
        }
    }
    if (!state->stream && !paused && game->run->mode == GM_PLAYING)
    {
        enemy_array_update(game, &config, dt);
        pickup_array_update(game, &config, dt);
    }
    if (!state->stream) signs_update(game);
    talk_update(game, &config, fminf(GetFrameTime(), 0.1f));
    particle_array_update(game, dt);
    scarf_update(game, dt, time);
    game->shake = fmaxf(0.0f, game->shake - dt * 2.5f);
    game->hurt_flash = fmaxf(0.0f, game->hurt_flash - dt * 2.0f);
    game->run->portal_flash = fmaxf(0.0f, game->run->portal_flash - dt * 0.8f);

    if (!state->server && !paused && !ui_busy && !game->touch_mode) direct_manipulation_update(game, h, &config, mouse_tiles, alt_down);
    else game->drag_mode = DM_NONE;
    feedback_update(game, GetFrameTime());
    save_frame_close(game);

    float depth = game->player->y - game->surface_y[clamp_int32((int)game->player->x,0,WORLD_WIDTH-1)];
    float danger = game->run->seals == 3 ? 1 : 0;
    for (uint32 i=0; i<game->run->enemy_count; i++)
    {
        Enemy *e = &game->enemies[i];
        float distance = Vector2Distance(player_center(game->player),vector2_make(e->x,e->y));
        danger = fmaxf(danger, .75f-distance*.06f);
    }
    sound_update(&game->sound, config.mute ? 0 : mrui_clampf(config.music_volume,0,1),
                 config.mute ? 0 : mrui_clampf(config.sfx_volume,0,1), mrui_clampf(depth/30,0,1), paused ? 0 : danger);

    /* ---- autosave config ---- */
    game->save_timer += dt;
    if (!state->server && game->save_timer >= 5.0f)
    {
        game->save_timer = 0.0f;
        config_autosave(h, &state->ui);
    }
    game->game_save_timer += dt;
    if (!state->server && game->game_save_timer >= config.save_interval)
    {
        game->game_save_timer = 0.0f;
        game_save_write(game, state, 0);
    }

    /* ---- light the visible area ---- */
    top_left = GetScreenToWorld2D(vector2_make(0.0f, 0.0f), game->camera);
    bottom_right = GetScreenToWorld2D(vector2_make((float)screen_width, (float)screen_height), game->camera);
    view_x0 = clamp_int32((int32)floorf(top_left.x / TILE_PIXELS) - 1, 0, WORLD_WIDTH - 1);
    view_y0 = clamp_int32((int32)floorf(top_left.y / TILE_PIXELS) - 1, 0, WORLD_HEIGHT - 1);
    view_x1 = clamp_int32((int32)ceilf(bottom_right.x / TILE_PIXELS) + 1, 0, WORLD_WIDTH - 1);
    view_y1 = clamp_int32((int32)ceilf(bottom_right.y / TILE_PIXELS) + 1, 0, WORLD_HEIGHT - 1);

    light_map_compute(game, &config, view_x0, view_y0, view_x1, view_y1);
    if (!paused) ambient_update(game, view_x0, view_y0, view_x1, view_y1, dt);

    /* ---- GPU art: baked on first use and after every reload ---- */
    if (!game->art_ready || game->art_reload != state->reload_count)
    {
        art_bake(game);
        game->art_reload = state->reload_count;
    }
    {
        /* light to texels, through a gentle curve that lifts the half-lit areas */
        uint8 curve[256];
        int32 x, y;
        for (x = 0; x < 256; x++) curve[x] = (uint8)(powf((float)x / 255.0f, 0.75f) * 255.0f + 0.5f);
        for (y = 0; y < game->light_height; y++)
        {
            for (x = 0; x < game->light_width; x++)
            {
                const float *light = game->light[y][x];
                game->light_pixels[y * game->light_width + x] = color_make(curve[(int32)(fminf(light[0], 1.0f) * 255.0f)],
                                                                           curve[(int32)(fminf(light[1], 1.0f) * 255.0f)],
                                                                           curve[(int32)(fminf(light[2], 1.0f) * 255.0f)], 255);
            }
        }
        UpdateTextureRec(game->light_texture, rectangle_make(0.0f, 0.0f, (float)game->light_width, (float)game->light_height), game->light_pixels);
    }
    game->minimap_timer -= dt;
    if (game->minimap_timer <= 0.0f)
    {
        minimap_update(game, &config);
        game->minimap_timer = 0.4f;
    }

    /* the drawn camera: shaken, and snapped to whole screen pixels so tiles stay crisp */
    view = game->camera;
    if (game->shake > 0.0f)
    {
        float strength = game->shake * game->shake * 6.0f;
        view.offset.x += sinf(time * 71.0f) * strength;
        view.offset.y += cosf(time * 53.0f) * strength;
    }
    view.target.x = roundf(view.target.x * view.zoom) / view.zoom;
    view.target.y = roundf(view.target.y * view.zoom) / view.zoom;

    /* ---- draw ---- */
    BeginDrawing();
    ClearBackground(BLACK);
    sky_draw(game, &config, view, screen_width, screen_height, time);

    BeginMode2D(view);
    world_draw(game, view_x0, view_y0, view_x1, view_y1, time);
    signs_draw(game, view_x0, view_y0, view_x1, view_y1);
    pickup_array_draw(game, time);
    enemy_array_draw(game, time);
    if (state->stream) network_draw_players(game,&config,time);
    if (game->run->mode == GM_PLAYING)
    {
        uint32 slot = 0;
        slot = game->net.local;
        player_draw(game,game->player,&config,time,slot);
    }
    particle_array_draw(game, 0);

    /* light: one smooth texture multiplied over everything drawn so far */
    if (game->light_width > 0)
    {
        BeginBlendMode(BLEND_MULTIPLIED);
        DrawTexturePro(game->light_texture, rectangle_make(0.0f, 0.0f, (float)game->light_width, (float)game->light_height),
                       rectangle_make((float)game->light_x0 * TILE_PIXELS, (float)game->light_y0 * TILE_PIXELS,
                                      (float)game->light_width * TILE_PIXELS, (float)game->light_height * TILE_PIXELS),
                       vector2_make(0.0f, 0.0f), 0.0f, WHITE);
        EndBlendMode();
    }
    BeginBlendMode(BLEND_ADDITIVE);
    glow_pass_draw(game, &config, view_x0, view_y0, view_x1, view_y1, time);
    EndBlendMode();

    if (game->slash_time > 0)
    {
        Vector2 c = Vector2Scale(player_center(game->player),TILE_PIXELS);
        float a = game->player->swing_angle * RAD2DEG;
        float radius = 62 - game->slash_time*90;
        DrawRing(c, radius-8*game->slash_time*5,radius,a-69,a+69,24,ColorAlpha(GOLD,game->slash_time*3));
        DrawRing(c, radius-1,radius+1,a-53,a+53,24,ColorAlpha(WHITE,game->slash_time*4));
    }
    for (uint32 i=0; i<game->bolt_count; i++)
    {
        Bolt *b = &game->bolts[i];
        Vector2 at = Vector2Scale(b->at,TILE_PIXELS);
        Vector2 tail = Vector2Subtract(at,Vector2Scale(b->velocity,.52f));
        Color col = b->kind==HOSTILE ? color_make(255,67,46,255) : b->kind==PRISM ? VIOLET : GOLD;
        glow_draw(game,at,26,ColorAlpha(col,.65f));
        DrawLineEx(at,tail,2,col);
        DrawCircleV(at,b->kind==HOSTILE ? 4 : 2.5f,col);
        DrawCircleV(at,1.6f,WHITE);
    }

    /* Keep the stick's aim visible even when the ray only reaches empty air. */
    if (!paused && !ui_busy && game->run->mode == GM_PLAYING && (touch.held & TB_MINE) &&
        !game->wait_release && Vector2LengthSqr(touch.dig) > 0)
    {
        Vector2 origin = player_center(game->player);
        Vector2 direction = touch.dig;
        float distance = stick_mining ? Vector2Distance(origin,mouse_tiles)-.6f : game->run->touch_place ? 2 : config.reach;
        Color tint = stick_mining ? MINT : game->run->touch_place ? GOLD : IVORY;
        if (game->stick_enemy >= 0 && (uint32)game->stick_enemy < game->run->enemy_count)
        {
            const Enemy *foe = &game->enemies[game->stick_enemy];
            Vector2 to = Vector2Subtract(enemy_center(foe),origin);
            direction = Vector2Normalize(to);
            distance = Vector2Length(to)-foe->width*.5f-.25f;
            tint = TARGET_RED;
        }
        for (float d = .85f; d < distance; d += .45f)
        {
            Vector2 point = Vector2Scale(Vector2Add(origin,Vector2Scale(direction,d)),TILE_PIXELS);
            DrawCircleV(point,1.3f,INK);
            DrawCircleV(point,.85f,tint);
        }
        if (stick_building)
        {
            Rectangle tile = rectangle_make(floorf(build_at.x)*TILE_PIXELS,floorf(build_at.y)*TILE_PIXELS,TILE_PIXELS,TILE_PIXELS);
            item_icon_draw(game,HOTBAR_ITEMS[game->run->hotbar_index],tile.x,tile.y,TILE_PIXELS,.45f);
            DrawRectangleLinesEx(tile,1.6f,GOLD);
        }
        if (stick_mining)
        {
            float x = floorf(mouse_tiles.x)*TILE_PIXELS, y = floorf(mouse_tiles.y)*TILE_PIXELS;
            Rectangle tile = rectangle_make(x,y,TILE_PIXELS,TILE_PIXELS);
            DrawRectangleRec(tile,ColorAlpha(MINT,.13f));
            DrawRectangleLinesEx(rectangle_make(x-1,y-1,TILE_PIXELS+2,TILE_PIXELS+2),3,INK);
            DrawRectangleLinesEx(tile,1.6f,MINT);
            DrawRectangleRec(rectangle_make(x,y+TILE_PIXELS+1,TILE_PIXELS,2),INK);
            DrawRectangleRec(rectangle_make(x,y+TILE_PIXELS+1,TILE_PIXELS*game->run->mine_progress,2),BRASS);
        }
    }
    else if (!paused && !ui_busy && game->run->mode == GM_PLAYING && (!game->touch_mode || touch.aiming))
    {
        int in_reach = Vector2Distance(mouse_tiles, player_center(game->player)) <= config.reach;
        Rectangle cursor = rectangle_make(floorf(mouse_tiles.x) * TILE_PIXELS, floorf(mouse_tiles.y) * TILE_PIXELS, TILE_PIXELS, TILE_PIXELS);
        float pulse = 0.6f + 0.4f * sinf(time * 6.0f);
        DrawRectangleRounded(cursor, 0.25f, 4, in_reach ? color_make(255, 255, 255, (int32)(24.0f * pulse)) : color_make(255, 80, 80, 16));
        DrawRectangleRoundedLinesEx(cursor, 0.25f, 4, 1.0f, in_reach ? color_make(255, 255, 255, (int32)(200.0f * pulse)) : color_make(255, 80, 80, 90));
    }
    if (!paused && game->run->mode == GM_PLAYING) manipulation_handles_draw(game, &config, mouse_tiles, alt_down && !ui_busy);
    if (config.show_debug) debug_draw(game);
    EndMode2D();

    DrawTexturePro(game->vignette_texture, rectangle_make(0.0f, 0.0f, 128.0f, 128.0f),
                   rectangle_make(0.0f, 0.0f, (float)screen_width, (float)screen_height), vector2_make(0.0f, 0.0f), 0.0f, WHITE);
    if (game->hurt_flash > 0.0f)
        DrawRectangleGradientV(0, 0, screen_width, screen_height, color_make(255, 30, 40, (int32)(game->hurt_flash * 50.0f)),
                               color_make(255, 30, 40, (int32)(game->hurt_flash * 110.0f)));

    int tuning = !game->touch_mode && !paused && (ui_busy || state->ui.status_timer > 0 || state->ui.show_schema_hud ||
                  IsKeyPressed(KEY_TAB) || IsMouseButtonPressed(MOUSE_BUTTON_RIGHT));
    if (game->stick_enemy >= 0 && (uint32)game->stick_enemy < game->run->enemy_count && game->run->mode == GM_PLAYING)
        combat_marker_draw(&game->enemies[game->stick_enemy],view);
    if (!game->title && !game->forge_open && !game->run->show_help && game->run->mode == GM_PLAYING)
        talk_draw(game, &config, view, screen_width, screen_height,
                  talk_list_at(screen_width, screen_height, game->touch_mode));
    if (!tuning) hud_draw(game, &config, view, screen_width, screen_height, time, touch.dig, touch.move, stick_mining);
    if (state->stream && !tuning && !game->forge_open && !game->run->show_help)
    {
        Vector2 at = network_plaque_at(screen_width,screen_height,game->touch_mode);
        int x = (int)at.x, y = (int)at.y;
        plaque(x,y,128,20,BORDER);
        if (!game->touch_mode) text_shadow_draw("T  Talk    G  Sign",x+138,y+4,14,IVORY);
        mrui_draw_centered_text(TextFormat("P%u   /   %u ONLINE",game->net.local+!!game->net.frame.guests[0].id,game->net.count),x+64,y+10,12,MINT);
    }
#if !defined(__EMSCRIPTEN__)
    if (game->talk_open) talk_field_draw(game, screen_width, screen_height, time);
#endif
    if (config.show_debug)
        DrawText(TextFormat("%d fps   save %.2f ms, %u KB every %.1f s", GetFPS(), game->save_milliseconds, (uint32)(game->save_size / 1024u), config.save_interval),
                 12, screen_height - 22, 10, RAYWHITE);

    /* The tuning UI needs a mouse and keyboard: touch screens get the plain game. */
    if (tuning)
        mrui_update_and_draw(&state->config, &state->ui, config_create_default, app_hit_test, game,
                             APP_GROUPS, ARRAY_COUNT(APP_GROUPS), screen_width, screen_height);

    if (state->server) network_hide(game);
    EndDrawing();
}

void app_shutdown(AppState *state)
{
    GameState *game = game_state_from_app(state);
    if (game->magic == GAME_MAGIC && game->layout_size == (uint32)sizeof(GameState))
    {
        sound_stop(&game->sound);
        if (!state->server) game_save_write(game, state, 1);
    }
    if (state->config != NULL)
    {
        if (!state->server) config_autosave(state->config, &state->ui);
        marshal_handle_free(state->config);
        state->config = NULL;
    }
}
