/* Included after the saved game types in game.c. Bump schema on wire changes. */
#define DELVE_SCHEMA 0x444c5605u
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
    uint32 bolt_count, level, xp, seals, gear, tonics, wardens;
    uint32 inventory[ITEM_COUNT];
    uint32 epoch, seed, floor, gold, kills, enemy_count, pickup_count;
    int32 portal_x, portal_y, max_health;
    float run_time, move_speed, jump_speed, gravity, reach, mine_speed;
    int32 surface_y[WORLD_WIDTH];
    uint8 tiles[WORLD_HEIGHT][WORLD_WIDTH];
    Talk talk;
} NetFrame;

typedef char net_frame_fits[sizeof(NetFrame) <= MS_FRAME_MAX ? 1 : -1];

typedef struct {
    MsStream *stream;
    NetFrame frame;
    uint32 sessions[DELVE_PLAYERS], next_id;
    Guest previous[DELVE_PLAYERS];
    Command commands[DELVE_PLAYERS];    /* host: this step's input of each guest */
    MotionInput motion[DELVE_PLAYERS];  /* the buttons each guest moved with in the last host step */
    Command inputs[INPUT_HISTORY];
    uint32 sequence, jump, applied, local, count;
    float accumulator, blend;
    int jump_pressed, dedicated;
    uint32 action_tick;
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
enum { NET_FIRE=3, NET_DIG_DOWN=4, NET_BOW=5 };
