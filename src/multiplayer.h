/* Included after the saved game types in game.c. Bump schema on wire changes. */
#define DELVE_SCHEMA 0x444c5608u
#define NET_DT (1.0f / 60.0f)
#define INPUT_HISTORY 128u

typedef struct {
    uint32 sequence, jump; /* sequence of the latest jump press, repeated until the next */
    Vector2 aim;
    uint8 left, right, held, use, place, slot, speed, weapon;
    uint32 action_tick; /* Repeat one-shot actions until the next edge. */
    uint8 actions, recipe, reserved[2];
    uint32 say_tick;    /* the same for the latest thing said or written */
    uint8 say_kind;     /* TALK_* */
    char say[SAY_MAX + 3u];
} Command;

typedef struct {
    Player body;
    Tool tool;
    uint32 id, processed;
    float dash_time, dash_cooldown, slash_time;
    uint8 jumped, reserved[3];
} Guest;

/* Only gameplay data crosses the network. The allocation tables, crash
   recovery markers, config editor and exploration map stay on each machine. */
typedef struct {
    Guest guests[DELVE_PLAYERS];
    Enemy enemies[ENEMY_MAX];
    Pickup pickups[PICKUP_MAX];
    Bolt bolts[128];
    uint32 bolt_count, level, xp, seals, gear, tonics, wardens, chain, form;     /* form: RunState.reserved[RESERVED_FORM] */
    uint32 inventory[ITEM_COUNT];
    uint32 epoch, seed, floor, gold, kills, enemy_count, pickup_count;
    int32 portal_x, portal_y, max_health;
    float run_time, move_speed, jump_speed, gravity, reach, mine_speed;
    int32 surface_y[WORLD_WIDTH];
    uint8 tiles[WORLD_HEIGHT][WORLD_WIDTH];
    Talk talk;
} NetFrame;

typedef char net_frame_fits[sizeof(NetFrame) <= MS_FRAME_MAX ? 1 : -1];

/* What a guest shows of enemies, loot and shots. Browsers get 20 updates a second:
   each thing glides from where it was last drawn to where the newest one has it. */
enum { GLIDE_ENEMY, GLIDE_PICKUP, GLIDE_BOLT, GLIDE_KINDS };
#ifndef GLIDE_SECONDS
#if defined(__EMSCRIPTEN__)
#define GLIDE_SECONDS 0.06f         /* a little longer than an update takes, so that a late one stops nothing */
#else
#define GLIDE_SECONDS NET_DT        /* a native host sends every tick */
#endif
#endif
#define GLIDE_MAX PICKUP_MAX        /* the largest of the three */
typedef struct {
    uint32 count;
    Vector2 from[GLIDE_MAX], to[GLIDE_MAX];     /* to is also the real place while network_show has it covered */
    uint8 kind[GLIDE_MAX];
    int32 health[GLIDE_MAX];                    /* of enemies, to show blows that landed */
} Glide;

typedef struct {
    MsStream *stream;
    NetFrame frame;
    uint32 sessions[DELVE_PLAYERS], next_id;
    Guest previous[DELVE_PLAYERS];
    Command commands[DELVE_PLAYERS];    /* host: this step's input of each guest */
    MotionInput motion[DELVE_PLAYERS];  /* the buttons each guest moved with in the last host step */
    Command inputs[INPUT_HISTORY];
    uint32 sequence, jump, applied, local, count;
    float accumulator, blend, glide;
    Vector2 correction;                 /* guest: from where the own miner is to where it is drawn */
    Vector2 covered;                    /* where it is, while network_show has moved it */
    Glide shown[GLIDE_KINDS];
    int jump_pressed, dedicated;
    uint32 action_tick;
    uint32 dash_tick;                   /* guest: a dash shown here that the host has not confirmed, or 0 */
    uint8 pending_actions, pending_recipe, actions, recipe;
    uint8 use, place;                   /* a press and where it was, until a tick has used them */
    Vector2 use_aim;
    uint32 say_tick;                    /* like action_tick; say_wait holds a second one back until the host takes it */
    uint8 pending_say, say_kind;
    char pending_text[SAY_MAX + 1u], say[SAY_MAX + 1u];
    float say_wait;
    float talk_wait[DELVE_PLAYERS], talk_budget;    /* host: who may speak again when, and all together */
    uint8 talk_held;                    /* host: accepted orders wait in here, for whoever set this to carry them out */
    uint32 order_count;
    TalkOrder orders[TALK_ORDERS];
    double rate_time;
    uint64 last_bytes;
    float rate;
} Multiplayer;

enum { ACT_DASH=1, ACT_DRINK=2 };
enum { NET_FIRE=3, NET_DIG_DOWN=4, NET_BOW=5, NET_BUILD=6 };   /* at most 7: three bits in wire.h */
