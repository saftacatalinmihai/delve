/* The miner's log: what this player has ever found, kept between runs. It is a set
   of bits on the player's own machine (a small file, or localStorage in a browser),
   filled in by looking at the state that every client has, so it works the same
   alone and online. The server keeps none. Included by game.c after depths.h. */

enum { ODD_HANDMADE, ODD_GRUG, ODD_METAL, ODD_TOP, ODD_IDLE, ODD_BUG, ODD_POINTER, ODD_CHAIN, ODD_COUNT };
static const struct { const char *name, *hint, *said; } ODDITIES[ODD_COUNT] = {
    { "Made by hand",    "Write on a sign how this mine was made",  "MADE BY HAND    The sign blooms" },
    { "Grug brained",    "Sign with the name of the club's owner",  "GRUG SEE SIGN. GRUG HAPPY" },
    { "Bare metal",      "Dig until nothing is left to dig",        "BARE METAL    There is no layer below this one" },
    { "Top of the stack","Climb thirty blocks above the grass",     "TOP OF THE STACK    Mind the overflow" },
    { "Idle loop",       "Do nothing at all for one minute",        "IDLE LOOP    while (1) { rest(); }" },
    { "Reproduced it",   "Catch what stops when you look",          "HEISENBUG FIXED    It worked on your machine" },
    { "Dereferenced",    "Catch the gold that runs away",           "STRAY POINTER FREED    Exactly once" },
    { "Tight loop",      "Ten kills in one chain",                  "TIGHT LOOP    Ten in a row" },
};

enum {
    LOG_RELIC    = 0,
    LOG_CARVING  = LOG_RELIC + RELIC_COUNT,
    LOG_GUARDIAN = LOG_CARVING + 16,
    LOG_TWIST    = LOG_GUARDIAN + GUARDIAN_COUNT,
    LOG_ROOM     = LOG_TWIST + TWIST_COUNT - 1,
    LOG_ODDITY   = LOG_ROOM + ROOM_COUNT,
    LOG_COUNT    = LOG_ODDITY + ODD_COUNT
};
typedef char log_has_a_place_for_every_carving[sizeof CARVINGS / sizeof CARVINGS[0] == 16 ? 1 : -1];
typedef char log_fits_in_one_word[LOG_COUNT <= 64 ? 1 : -1];
#define LOG_PER_TONIC 12u        /* discoveries for one more tonic at the start of a solo run */

static void announce(GameState *game, const char *message);
static void save_path_make(char *buffer, size_t size, const char *file_name, const char *suffix);

static int log_has(uint64 found, uint32 entry) { return (int)((found >> entry) & 1u); }

static uint32 log_count(uint64 found, uint32 first, uint32 count)
{
    uint32 i, total = 0;
    for (i = first; i < first + count; i++) total += (uint32)log_has(found, i);
    return total;
}

static uint32 log_tonics(uint64 found) { return log_count(found, 0u, LOG_COUNT) / LOG_PER_TONIC; }

/* Text, so that a player can read it, carry it to another machine or start over. */
static void log_read(GameState *game)
{
    unsigned int high = 0, low = 0;
    game->log_read = 1;
#if defined(__EMSCRIPTEN__)
    high = (unsigned int)EM_ASM_INT({ try { return parseInt((localStorage.getItem('delveLog') || '').slice(0, 8), 16) | 0; } catch (e) { return 0; } });
    low = (unsigned int)EM_ASM_INT({ try { return parseInt((localStorage.getItem('delveLog') || '').slice(8, 16), 16) | 0; } catch (e) { return 0; } });
#else
    char path[512];
    FILE *file;
    save_path_make(path, sizeof(path), SAVE_FILE, ".log");
    file = fopen(path, "r");
    if (file != NULL)
    {
        if (fscanf(file, "%8x%8x", &high, &low) != 2) high = low = 0;
        fclose(file);
    }
#endif
    game->found |= ((uint64)high << 32 | low) & (((uint64)1 << LOG_COUNT) - 1u);
}

static void log_write(const GameState *game)
{
    unsigned int high = (unsigned int)(game->found >> 32), low = (unsigned int)game->found;
#if defined(__EMSCRIPTEN__)
    EM_ASM({
        var hex = function (n) { return (n >>> 0).toString(16).padStart(8, '0'); };
        try { localStorage.setItem('delveLog', hex($0) + hex($1)); } catch (e) {}
    }, high, low);
#else
    char path[512], temporary_path[520];
    FILE *file;
    int ok;
    save_path_make(path, sizeof(path), SAVE_FILE, ".log");
    save_path_make(temporary_path, sizeof(temporary_path), SAVE_FILE, ".log.tmp");
    file = fopen(temporary_path, "w");
    if (file == NULL) return;
    ok = fprintf(file, "%08x%08x\n", high, low) > 0;
    ok = (fclose(file) == 0) && ok;
    if (ok) rename(temporary_path, path);
#endif
}

/* 1 the first time ever. */
static int log_find(GameState *game, uint32 entry)
{
    if (log_has(game->found, entry)) return 0;
    game->found |= (uint64)1 << entry;
    log_write(game);
    sound_play(&game->sound, FX_LEVEL);
    return 1;
}

static void log_oddity(GameState *game, uint32 oddity)
{
    if (!log_find(game, LOG_ODDITY + oddity)) return;
    announce(game, ODDITIES[oddity].said);
    game->notice_time = 5.0f;
}

/* word in lower case letters */
static int text_has_word(const char *text, const char *word)
{
    size_t length = strlen(word), i;
    for (; *text; text++)
    {
        for (i = 0; i < length && text[i] && (text[i] | 32) == word[i]; i++) {}
        if (i == length) return 1;
    }
    return 0;
}

/* Is there a sign with that word near this place? */
static int sign_says(const GameState *game, Vector2 at, const char *word)
{
    uint32 i;
    for (i = 0; i < TALK_SIGNS; i++)
    {
        const TalkSign *s = &game->talk.signs[i];
        if (s->text[0] && fabsf((float)s->x - at.x) < 7.0f && fabsf((float)s->y - at.y) < 7.0f && text_has_word(s->text, word)) return 1;
    }
    return 0;
}

/* The nearest altar or tablet within three tiles. */
static int stone_near(const GameState *game, Vector2 at, int32 *found_x, int32 *found_y)
{
    int32 x, y, cx = (int32)floorf(at.x), cy = (int32)floorf(at.y);
    float best = 3.0f;
    for (y = cy - 3; y <= cy + 3; y++)
        for (x = cx - 3; x <= cx + 3; x++)
        {
            uint8 kind = world_tile_get(game, x, y);
            float d = Vector2Distance(at, vector2_make((float)x + 0.5f, (float)y + 0.5f));
            if ((kind != TK_ALTAR && kind != TK_TABLET) || d >= best) continue;
            best = d;
            *found_x = x;
            *found_y = y;
        }
    return best < 3.0f;
}

/* Once per drawn frame while playing. Looks only at what a guest knows too. */
static void log_update(GameState *game, float dt)
{
    const RunState *r = game->run;
    const Player *p = game->player;
    Vector2 at = vector2_make(p->x + p->width * 0.5f, p->y + p->height * 0.5f);
    int32 column = clamp_int32((int32)at.x, 0, WORLD_WIDTH - 1), x, y;
    float feet = p->y + p->height;
    uint32 i, twist = floor_twist(r);

    for (i = 0; i < RELIC_COUNT; i++) if (has_relic(r, i)) log_find(game, LOG_RELIC + i);
    if (twist != TWIST_NONE) log_find(game, LOG_TWIST + twist - 1u);
    if (r->seals == 4u) log_find(game, LOG_GUARDIAN + floor_guardian(r));
    if (hidden_room_holds(game, at) && log_find(game, LOG_ROOM + hidden_room_kind(r)))
    {
        announce(game, TextFormat("SECRET FOUND    %s", HIDDEN_ROOMS[hidden_room_kind(r)].name));
        game->notice_time = 5.0f;
    }
    else if (stone_near(game, at, &x, &y) && world_tile_get(game, x, y) == TK_TABLET && !carving_is_map(game, x, y) &&
             !hidden_room_holds(game, vector2_make((float)x + 0.5f, (float)y + 0.5f)))
        log_find(game, LOG_CARVING + carving_index(r, x, y));

    /* A closed room gives itself away to whoever digs past it. */
    if (!game->hollow_heard && hidden_room_sealed(game, &x, &y) && !hidden_room_holds(game, at) &&
        Vector2Distance(at, vector2_make((float)x, (float)y)) < 13.0f)
    {
        float dx = (float)x + 0.5f - at.x, dy = (float)y - at.y;
        game->hollow_heard = 1;
        announce(game, TextFormat("The rock rings hollow    %s", fabsf(dx) > fabsf(dy) ? dx < 0 ? "to the west" : "to the east" : dy < 0 ? "above" : "below"));
        game->notice_time = 5.0f;
    }

    if (sign_says(game, at, "handmade")) log_oddity(game, ODD_HANDMADE);
    if (sign_says(game, at, "grug")) log_oddity(game, ODD_GRUG);
    if (feet >= (float)(WORLD_HEIGHT - 2) - 0.1f) log_oddity(game, ODD_METAL);
    if (p->on_ground && feet <= (float)game->surface_y[column] - 30.0f) log_oddity(game, ODD_TOP);
    if (game->slain & (1u << EK_BUG)) log_oddity(game, ODD_BUG);
    if (game->slain & (1u << EK_POINTER)) log_oddity(game, ODD_POINTER);
    game->slain = 0;
    if (game->chain >= 10u) log_oddity(game, ODD_CHAIN);
    game->idle_time = p->on_ground && fabsf(p->vx) < 0.01f && p->swing_timer <= 0 && !game->chain ? game->idle_time + dt : 0;
    if (game->idle_time > 60.0f) log_oddity(game, ODD_IDLE);
}
