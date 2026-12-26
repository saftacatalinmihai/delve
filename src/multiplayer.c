/* LAN and web co-op, included by game.c. Simulate all players on the host. The
   client runs only collision/movement against its last confirmed terrain. */
static PlayerInput command_movement(Command cmd, uint32 processed)
{
    PlayerInput input;
    input.move_x = (float)!!cmd.right - (float)!!cmd.left;
    if (cmd.speed) input.move_x *= cmd.speed / 255.0f;
    input.jump_pressed = cmd.jump > processed && cmd.jump <= cmd.sequence;
    input.jump_held = !!cmd.held;
    return input;
}

static void guest_spawn(GameState *game, uint32 slot, const GameConfig *config)
{
    Guest *g = &game->net.frame.guests[slot];
    player_reset_at_spawn(game, &g->body, slot);
    g->body.health = health_limit(game->run,config);
    g->jumped = 0;
    g->dash_time = g->dash_cooldown = g->slash_time = 0;
    g->tool.x = g->tool.y = -1;
    g->tool.progress = 0;
}

static void network_capture_frame(GameState *game, const GameConfig *config)
{
    Multiplayer *net = &game->net;
    NetFrame *f = &net->frame;
    RunState *r = game->run;
    f->guests[0].id = !net->dedicated;
    f->guests[0].body = *game->player;
    f->guests[0].tool = (Tool){r->mine_x,r->mine_y,r->mine_progress,r->hotbar_index};
    f->level = r->level;
    f->xp = r->xp;
    f->gear = r->gear;
    f->seals = r->seals;
    f->tonics = r->tonics;
    f->wardens = r->wardens;
    f->chain = game->chain;
    f->form = r->reserved[RESERVED_FORM];
    f->bolt_count = game->bolt_count;
    memcpy(f->bolts,game->bolts,f->bolt_count*sizeof(Bolt));
    f->seed = r->run_seed;
    f->floor = r->floor;
    f->gold = r->gold;
    f->kills = r->kills;
    f->run_time = r->run_time;
    f->enemy_count = r->enemy_count;
    f->pickup_count = r->pickup_count;
    f->portal_x = r->portal_x;
    f->portal_y = r->portal_y;
    f->move_speed = config->move_speed;
    f->jump_speed = config->jump_speed;
    f->gravity = config->gravity;
    f->reach = config->reach;
    f->mine_speed = config->mine_speed;
    f->max_health = config->max_health;
    memcpy(f->inventory,r->inventory,sizeof f->inventory);
    memcpy(f->enemies,game->enemies,r->enemy_count*sizeof(Enemy));
    memcpy(f->pickups,game->pickups,r->pickup_count*sizeof(Pickup));
    memcpy(f->surface_y,game->surface_y,sizeof f->surface_y);
    memcpy(f->tiles,game->tiles,sizeof f->tiles);
    f->talk = game->talk;
}

static void network_publish(GameState *game, const GameConfig *config)
{
    network_capture_frame(game,config);
    if (game->net.stream) ms_publish(game->net.stream,&game->net.frame);
}

/* Everyone moves, then everyone works. A tile dug in this tick opens under all
   miners alike in the next one, whatever their slots, and the browser stream
   can predict every miner's movement from the rock as it was. */
static MotionInput network_move(GameState *game, const GameConfig *config, Command cmd, uint32 processed)
{
    PlayerInput move = command_movement(cmd,processed);
    MotionInput buttons = { move.move_x, (uint8)!!move.jump_pressed, (uint8)!!move.jump_held, 0, 0 };
    if (cmd.action_tick > processed && cmd.action_tick <= cmd.sequence)
    {
        if (cmd.actions & ACT_DASH)
        {
            buttons.dash = game->dash_cooldown <= 0;
            dash(game,move.move_x ? signf(move.move_x) : 0);
        }
        if (cmd.actions & ACT_DRINK) drink(game,config);
        if (cmd.recipe && cmd.recipe <= RECIPE_COUNT) forge(game,cmd.recipe-1);
    }
    game->slash_time = fmaxf(0,game->slash_time-NET_DT);
    player_update(game,game->player,config,move,NET_DT);
    return buttons;
}

/* A direction to build in, as the point the wire carries. Far off, so that it hardly turns
   while the miner moves on under way, but inside the world: the host drops anything else. */
static Vector2 build_aim(const Player *player, Vector2 direction)
{
    Vector2 from = player_center(player);
    float length = 40;
    if (direction.x > 0) length = fminf(length,(WORLD_WIDTH-1-from.x)/direction.x);
    if (direction.x < 0) length = fminf(length,(1-from.x)/direction.x);
    if (direction.y > 0) length = fminf(length,(WORLD_HEIGHT-1-from.y)/direction.y);
    if (direction.y < 0) length = fminf(length,(1-from.y)/direction.y);
    return Vector2Add(from,Vector2Scale(direction,fmaxf(length,0)));
}

/* The same authoritative tool and combat code runs for every miner. */
static void network_work(GameState *game, const GameConfig *config, Command cmd)
{
    if (cmd.use == NET_DIG_DOWN) dig_down(game,config,NET_DT);
    else if (cmd.use == NET_BUILD)
    {
        Vector2 tile;
        build_update(game,config,Vector2Normalize(Vector2Subtract(cmd.aim,player_center(game->player))),NET_DT,&tile);
    }
    else if (cmd.use == NET_FIRE || cmd.use == NET_BOW)
    {
        Vector2 v = Vector2Subtract(cmd.aim,player_center(game->player));
        weapon_fire(game,config,atan2f(v.y,v.x),cmd.use == NET_BOW ? BOW : game->run->weapon);
    }
    else local_tool_update(game,config,cmd.aim,cmd.use,cmd.place,NET_DT);
}

/* Swap only the active miner's transient fields. The world, enemies, loot and
   Marshal inventory remain shared. Restore the host before updating the world. */
static void network_guest_tick(GameState *game, Guest *g, const GameConfig *config, Command cmd, int work)
{
    RunState *r = game->run;
    Player *host = game->player;
    Tool saved = {r->mine_x,r->mine_y,r->mine_progress,r->hotbar_index};
    uint32 weapon = r->weapon;
    float dash_time = game->dash_time, cooldown = game->dash_cooldown, slash = game->slash_time;
    uint8 jumped = game->jumped;
    game->player = &g->body;
    game->jumped = g->jumped;
    game->dash_time = g->dash_time;
    game->dash_cooldown = g->dash_cooldown;
    game->slash_time = g->slash_time;
    r->weapon = cmd.weapon <= ((r->gear & GEAR(ROD)) ? PRISM : BOW) ? cmd.weapon : BLADE;
    r->hotbar_index = cmd.slot % HOTBAR_COUNT;
    r->mine_x = g->tool.x;
    r->mine_y = g->tool.y;
    r->mine_progress = g->tool.progress;
    if (work) network_work(game,config,cmd);
    else game->net.motion[g - game->net.frame.guests] = network_move(game,config,cmd,g->processed);
    g->tool = (Tool){r->mine_x,r->mine_y,r->mine_progress,r->hotbar_index};
    g->jumped = game->jumped;
    g->dash_time = game->dash_time;
    g->dash_cooldown = game->dash_cooldown;
    g->slash_time = game->slash_time;
    r->mine_x = saved.x;
    r->mine_y = saved.y;
    r->mine_progress = saved.progress;
    r->hotbar_index = saved.slot;
    r->weapon = weapon;
    game->player = host;
    game->jumped = jumped;
    game->dash_time = dash_time;
    game->dash_cooldown = cooldown;
    game->slash_time = slash;
}

typedef uint32 (*NetworkInputFn)(const void *context, uint32 slot, Command *out);

static uint32 network_stream_input(const void *context, uint32 slot, Command *out)
{
    return ms_input((const MsStream *)context,slot,out);
}

static void network_host_step(GameState *game, const GameConfig *config, Command local,
                              uint32 max_slots, NetworkInputFn input_fn, const void *input_ctx)
{
    Multiplayer *net = &game->net;
    RunState *run = game->run;
    uint32 slot, i, count = 0, limit = max_slots <= DELVE_PLAYERS ? max_slots : DELVE_PLAYERS;
    uint16 active[DELVE_PLAYERS];
    int descend;
    net->count = !net->dedicated;
    run->run_time += NET_DT;
    descend = 0;
    net->talk_budget = fminf(TALK_PER_SECOND,net->talk_budget+TALK_PER_SECOND*NET_DT);
    net->talk_wait[0] -= NET_DT;
    if (!net->dedicated)
    {
        talk_order(game,0,&local,local.sequence-1);
        network_move(game,config,local,local.sequence-1);
    }
    for (slot = 1; slot < limit; slot++)
    {
        Guest *g = &net->frame.guests[slot];
        Command cmd = {0};
        uint32 session = input_fn ? input_fn(input_ctx,slot,&cmd) : 0;
        if (net->sessions[slot] != session)
        {
            net->sessions[slot] = session;
            *g = (Guest){0};
            net->talk_wait[slot] = 0;
            if (session)
            {
                g->id = 2 + net->next_id++;
                guest_spawn(game,slot,config);
            }
        }
        if (!session) continue;
        active[count++] = (uint16)slot;
        if (!isfinite(cmd.aim.x) || !isfinite(cmd.aim.y) ||
            cmd.aim.x < 0 || cmd.aim.x >= WORLD_WIDTH || cmd.aim.y < 0 || cmd.aim.y >= WORLD_HEIGHT)
        {
            cmd.aim = player_center(&g->body);
            cmd.use = 0;
        }
        net->commands[slot] = cmd;
        network_guest_tick(game,g,config,cmd,0);
        net->talk_wait[slot] -= NET_DT;
        talk_order(game,slot,&cmd,g->processed);
        if (cmd.sequence > g->processed) g->processed = cmd.sequence;
    }
    net->count += count;
    if (!net->dedicated)
    {
        network_work(game,config,local);
        descend = player_touches_portal(game,game->player);
    }
    for (i = 0; i < count; i++)
    {
        Guest *g = &net->frame.guests[active[i]];
        network_guest_tick(game,g,config,net->commands[active[i]],1);
        if (player_touches_portal(game,&g->body)) descend = 1;
    }
    if (descend)
    {
        run->floor++;
        player_heal(game->player,3,health_limit(run,config));
        floor_enter(game,config);
        run->portal_flash = 1;
    }
    signs_update(game);
    bolts_update(game,NET_DT);
    enemy_array_update(game,config,NET_DT);
    pickup_array_update(game,config,NET_DT);
    if (game->player->health <= 0)
    {
        player_reset_at_spawn(game, game->player, 0);
        game->player->health = config->max_health;
        run->mine_progress = 0;
    }
    for (i = 0; i < count; i++)
        if (net->frame.guests[active[i]].body.health <= 0) guest_spawn(game,active[i],config);
}

static void network_host_tick(GameState *game, const GameConfig *config, Command local)
{
    network_host_step(game,config,local,MS_SLOTS,network_stream_input,game->net.stream);
    network_publish(game,config);
}

/* Never point the game at received metadata. Check indices and bounds before
   copying into locally created Marshal allocations. */
static int frame_valid(const NetFrame *f)
{
    uint32 i;
    const uint8 *tiles = (const uint8 *)f->tiles;
    if (!f->floor || !f->level || f->level > LEVEL_CAP || f->bolt_count > ARRAY_COUNT(f->bolts) || f->enemy_count > ENEMY_MAX || f->pickup_count > PICKUP_MAX ||
        f->portal_x < 0 || f->portal_x > WORLD_WIDTH-2 || f->portal_y < 0 || f->portal_y > WORLD_HEIGHT-3 ||
        f->max_health < 1 || f->max_health > 1000 ||
        !(f->gravity >= 1 && f->gravity <= 10000) || !(f->move_speed >= 0 && f->move_speed <= 500) ||
        !(f->jump_speed >= 0 && f->jump_speed <= 500) || !(f->reach >= 0 && f->reach <= 1000)) return 0;
    for (i = 0; i < DELVE_PLAYERS; i++)
    {
        const Player *p = &f->guests[i].body;
        if (!f->guests[i].id) continue;
        if (!(p->x >= -1 && p->x <= WORLD_WIDTH && p->y >= -21 && p->y <= WORLD_HEIGHT) ||
            !(fabsf(p->vx) < 1000 && fabsf(p->vy) < 1000) || p->width != 0.8f || p->height != 1.8f ||
            p->health < 0 || p->health > 1000 || f->guests[i].tool.slot >= HOTBAR_COUNT) return 0;
    }
    for (i = 0; i < f->enemy_count; i++)
        if (f->enemies[i].kind >= EK_COUNT || !(fabsf(f->enemies[i].x) < 2000 && fabsf(f->enemies[i].y) < 2000)) return 0;
    for (i = 0; i < f->pickup_count; i++)
        if (f->pickups[i].item >= ITEM_COUNT || !(fabsf(f->pickups[i].x) < 2000 && fabsf(f->pickups[i].y) < 2000)) return 0;
    for (i = 0; i < WORLD_WIDTH; i++) if (f->surface_y[i] < 0 || f->surface_y[i] >= WORLD_HEIGHT) return 0;
    for (i = 0; i < sizeof f->tiles; i++) if (tiles[i] >= TK_COUNT) return 0;
    return talk_valid(&f->talk);
}

static void network_predict(GameState *game, const GameConfig *config, Command cmd)
{
    if (!config->predict_moves) return;
    game->predicting = 1;
    /* The host takes a dash once, on the tick that asked for it. */
    if (cmd.action_tick == cmd.sequence && (cmd.actions & ACT_DASH))
        dash(game,(float)!!cmd.right - (float)!!cmd.left);
    player_update(game,game->player,config,command_movement(cmd,cmd.sequence-1),NET_DT);
    game->predicting = 0;
}

static float *glide_place(GameState *game, uint32 kind, uint32 i)
{
    return kind == GLIDE_ENEMY ? &game->enemies[i].x : kind == GLIDE_PICKUP ? &game->pickups[i].x : &game->bolts[i].at.x;
}

/* What a guest sees of a blow, if it can see it. */
static void strike_show(GameState *game, Vector2 at, Color color, uint32 count, uint32 effect)
{
    Vector2 own = player_center(game->player);
    if (fabsf(at.x-own.x) > 30 || fabsf(at.y-own.y) > 18) return;
    particle_burst(game,at.x,at.y,color,count,(float)count*.3f+4);
    sound_play(&game->sound,effect);
    if (effect == FX_KILL && Vector2Distance(at,own) < 12) game->shake = fmaxf(game->shake,.35f);
}

/* The rock near the own miner that an update has opened. Before the tiles are copied. */
static void digs_show(GameState *game, const NetFrame *f)
{
    int32 cx = (int32)game->player->x, cy = (int32)game->player->y, x, y;
    uint32 shown = 0;
    for (y = cy-9; y <= cy+10; y++)
        for (x = cx-14; x <= cx+14 && shown < 14; x++)
        {
            uint8 before = world_tile_get(game,x,y);
            if (x < 0 || y < 0 || x >= WORLD_WIDTH || y >= WORLD_HEIGHT || before == TK_AIR || f->tiles[y][x] != TK_AIR) continue;
            particle_burst(game,x+.5f,y+.5f,TILE_INFO[before].color,before == TK_CACHE || before == TK_ALTAR ? 30 : 9,before == TK_CACHE || before == TK_ALTAR ? 10 : 6);
            shown++;
        }
}

/* A new update has arrived. The arrays have no names in them, and removing one
   moves the last into its place: whoever is nearest is the same one. Something
   new, or something that jumped, starts where it is. */
static void network_glide(GameState *game, int reset, int kills)
{
    static const float reach[GLIDE_KINDS] = { 2, 3, 4 };     /* tiles; an arrow flies 1.6 between updates */
    static Vector2 from[GLIDE_MAX];
    uint32 kind, i, j;
    for (kind = 0; kind < GLIDE_KINDS; kind++)
    {
        Glide *g = &game->net.shown[kind];
        uint8 taken[GLIDE_MAX] = {0};
        uint32 count = kind == GLIDE_ENEMY ? game->run->enemy_count : kind == GLIDE_PICKUP ? game->run->pickup_count : game->bolt_count;
        if (reset) g->count = 0;
        for (i = 0; i < count; i++)
        {
            const float *place = glide_place(game,kind,i);
            Vector2 at = vector2_make(place[0],place[1]);
            uint8 type = kind == GLIDE_ENEMY ? game->enemies[i].kind : kind == GLIDE_PICKUP ? game->pickups[i].item : game->bolts[i].kind;
            uint32 found = g->count;
            float best = reach[kind];
            for (j = 0; j < g->count; j++)
            {
                float distance;
                if (taken[j] || g->kind[j] != type) continue;
                distance = Vector2Distance(g->to[j],at);
                if (distance < best) { best = distance; found = j; }
            }
            from[i] = at;
            if (found == g->count) continue;
            taken[found] = 1;
            from[i] = Vector2Lerp(g->from[found],g->to[found],game->net.glide);
            /* The host strikes the blows; here they are only seen to land. */
            if (kind == GLIDE_ENEMY && game->enemies[i].health < g->health[found])
                strike_show(game,vector2_make(at.x+game->enemies[i].width/2,at.y+game->enemies[i].height/2),color_make(255,230,144,255),8,FX_HIT);
        }
        for (j = 0; j < g->count && kind == GLIDE_ENEMY && kills; j++)
        {
            const EnemyInfo *info = &ENEMY_INFO[g->kind[j]];
            if (taken[j]) continue;
            strike_show(game,vector2_make(g->to[j].x+info->width/2,g->to[j].y+info->height/2),info->color,20,FX_KILL);
            game->slain |= 1u << g->kind[j];
            kills--;
        }
        memcpy(g->from,from,count*sizeof from[0]);
        for (i = 0; i < count; i++)
        {
            const float *place = glide_place(game,kind,i);
            g->to[i] = vector2_make(place[0],place[1]);
            if (kind == GLIDE_ENEMY) g->health[i] = game->enemies[i].health;
            g->kind[i] = kind == GLIDE_ENEMY ? game->enemies[i].kind : kind == GLIDE_PICKUP ? game->pickups[i].item : game->bolts[i].kind;
        }
        g->count = count;
    }
    game->net.glide = 0;
}

/* Between these two everything stands where a guest should see it. Only drawing
   belongs there: aiming and prediction need the real places. */
static void network_show(GameState *game, const GameConfig *config)
{
    Multiplayer *net = &game->net;
    uint32 kind, i;
    net->covered = vector2_make(game->player->x,game->player->y);
    if (!config->smooth_guests) return;
    game->player->x += net->correction.x;
    game->player->y += net->correction.y;
    for (kind = 0; kind < GLIDE_KINDS; kind++)
        for (i = 0; i < net->shown[kind].count; i++)
        {
            Vector2 at = Vector2Lerp(net->shown[kind].from[i],net->shown[kind].to[i],net->glide);
            float *place = glide_place(game,kind,i);
            place[0] = at.x;
            place[1] = at.y;
        }
}

static void network_hide(GameState *game)
{
    Multiplayer *net = &game->net;
    uint32 kind, i;
    game->player->x = net->covered.x;
    game->player->y = net->covered.y;
    for (kind = 0; kind < GLIDE_KINDS; kind++)
        for (i = 0; i < net->shown[kind].count; i++)
        {
            float *place = glide_place(game,kind,i);
            place[0] = net->shown[kind].to[i].x;
            place[1] = net->shown[kind].to[i].y;
        }
}

static int network_receive(GameState *game, GameConfig *config)
{
    Multiplayer *net = &game->net;
    MsStats stats = ms_stats(net->stream);
    const NetFrame *f = ms_latest(net->stream);
    const Guest *self;
    RunState *r = game->run;
    Vector2 drawn;
    uint32 i, first;
    int reset, kills;
    if (!f || !stats.slot)
    {
        net->applied = net->sequence = net->jump = 0;
        net->jump_pressed = 0;
        net->use = net->place = 0;
        net->pending_actions = net->pending_recipe = 0;
        net->action_tick = net->dash_tick = 0;
        net->say_tick = net->pending_say = 0;
        net->accumulator = 0;
        return 0;
    }
    self = &f->guests[stats.slot];
    if (!self->id || (net->applied != stats.tick && !frame_valid(f))) return 0;
    config->move_speed = f->move_speed;
    config->jump_speed = f->jump_speed;
    config->gravity = f->gravity;
    config->reach = f->reach;
    config->mine_speed = f->mine_speed;
    config->max_health = f->max_health;
    if (net->applied == stats.tick) return 1;
    reset = !net->applied || net->frame.epoch != f->epoch;
    game->talk = f->talk;
    if (!net->applied) game->heard = f->talk.serial;       /* said before we came */
    net->local = stats.slot;
    net->applied = stats.tick;
    net->blend = 0;
    memcpy(net->previous,reset ? f->guests : net->frame.guests,sizeof net->previous);
    memcpy(net->frame.guests,f->guests,sizeof f->guests);
    net->frame.epoch = f->epoch;
    net->count = 0;
    for (i = 0; i < DELVE_PLAYERS; i++) if (f->guests[i].id) net->count++;
    if (stats.count > net->count) net->count = stats.count;
    if (!reset && f->seals > r->seals) sound_play(&game->sound,FX_ORE);
    if (!reset && f->gear != r->gear) sound_play(&game->sound,FX_FORGE);
    if (!reset && f->level > r->level) sound_play(&game->sound,FX_LEVEL);
    if (!reset && f->tonics < r->tonics) sound_play(&game->sound,FX_HEAL);
    r->level = f->level;
    r->xp = f->xp;
    r->seals = f->seals;
    r->gear = f->gear;
    r->tonics = f->tonics;
    r->wardens = f->wardens;
    game->chain = f->chain;
    r->reserved[RESERVED_FORM] = (uint8)f->form;
    game->jumped = self->jumped;
    game->dash_time = self->dash_time;
    game->dash_cooldown = self->dash_cooldown;
    game->slash_time = self->slash_time;
    game->bolt_count = f->bolt_count;
    memcpy(game->bolts,f->bolts,f->bolt_count*sizeof(Bolt));
    if (r->run_seed != f->seed || r->floor != f->floor)
    {
        memset(game->explored,0,WORLD_WIDTH*WORLD_HEIGHT);
#if defined(__EMSCRIPTEN__)
        EM_ASM({     /* web/shell.html may have the map from an earlier visit */
            Module.delveSeen = function () { return HEAPU8.subarray($0, $0 + $1); };
            Module.recallMap($2 + ":" + $3);
        }, game->explored, WORLD_WIDTH*WORLD_HEIGHT, f->seed, f->floor);
#endif
    }
    if (!r->floor) r->hotbar_index = self->tool.slot;      /* first sight of this mine: the tool of the last visit */
    r->run_seed = f->seed;
    r->floor = f->floor;
    r->gold = f->gold;
    kills = reset || f->kills < r->kills ? 0 : (int)(f->kills-r->kills);
    r->kills = f->kills;
    r->run_time = f->run_time;
    r->enemy_count = f->enemy_count;
    r->pickup_count = f->pickup_count;
    r->portal_x = f->portal_x;
    r->portal_y = f->portal_y;
    r->mine_x = self->tool.x;
    r->mine_y = self->tool.y;
    r->mine_progress = self->tool.progress;
    r->mode = GM_PLAYING;
    memcpy(r->inventory,f->inventory,sizeof f->inventory);
    memcpy(game->enemies,f->enemies,f->enemy_count*sizeof(Enemy));
    memcpy(game->pickups,f->pickups,f->pickup_count*sizeof(Pickup));
    network_glide(game,reset,kills);
    memcpy(game->surface_y,f->surface_y,sizeof f->surface_y);
    if (!reset) digs_show(game,f);
    memcpy(game->tiles,f->tiles,sizeof f->tiles);
    if (reset)
    {
        game->camera.target = Vector2Scale(player_center(&self->body),TILE_PIXELS);
        game->minimap_timer = 0;
        game->particle_count = 0;
        r->portal_flash = 1;
    }
    if (!reset && game->player->health > self->body.health) { game->hurt_flash = 1; sound_play(&game->sound,FX_HURT); }
    if (!reset && self->body.attack_cooldown > game->player->attack_cooldown)
        sound_play(&game->sound,self->slash_time > 0 ? FX_SLASH : r->weapon == PRISM ? FX_MAGIC : FX_BOW);
    else if (!reset && self->body.swing_timer > game->player->swing_timer) sound_play(&game->sound,FX_MINE);
    drawn = Vector2Add(vector2_make(game->player->x,game->player->y),net->correction);
    *game->player = self->body;
    first = self->processed;
    /* While a command is late the host repeats the one before it and counts on,
       past a dash it has not heard of yet. That dash is still to come: keep it. */
    if (reset || self->dash_cooldown > 0.5f || net->sequence-net->dash_tick > 30) net->dash_tick = 0;
    if (net->dash_tick && first >= net->dash_tick) first = net->dash_tick-1;
    if (!reset && self->processed <= net->sequence && net->sequence-first < INPUT_HISTORY)
        for (i = first; i < net->sequence; i++)
            network_predict(game,config,net->inputs[(i+1)%INPUT_HISTORY]);
    /* The host is right, but the miner need not jump there: network_step wears the difference off. */
    net->correction = Vector2Subtract(drawn,vector2_make(game->player->x,game->player->y));
    if (reset || !config->smooth_guests || Vector2Length(net->correction) > 3) net->correction = vector2_make(0,0);     /* a respawn, not an error */
    return 1;
}

static void network_step(GameState *game, const GameConfig *config, PlayerInput input,
                         Vector2 aim, int use, int place, float dt)
{
    Multiplayer *net = &game->net;
    net->jump_pressed |= input.jump_pressed;
    if (use) { net->use = (uint8)use; net->place = !!place; net->use_aim = aim; }
    net->accumulator += dt;
    net->say_wait -= dt;
#if defined(__EMSCRIPTEN__)
    net->blend = fminf(1,net->blend+dt*20); /* gateway publishes at 20 Hz */
#else
    net->blend = fminf(1,net->blend+dt/NET_DT);
#endif
    net->glide = fminf(1,net->glide+dt/GLIDE_SECONDS);
    net->correction = Vector2Scale(net->correction,expf(-15*dt));
    while (net->accumulator >= NET_DT)
    {
        Command cmd = {0};
        float cooldown;
        net->accumulator -= NET_DT;
        cmd.sequence = ++net->sequence;
        if (net->jump_pressed) net->jump = cmd.sequence;
        net->jump_pressed = 0;
        cmd.jump = net->jump;
        /* A lifted finger points at the corner of the screen, so a press keeps its own aim. */
        cmd.aim = net->use ? net->use_aim : aim;
        cmd.use = net->use ? net->use : (uint8)use;
        cmd.place = net->use ? net->place : !!place;
        net->use = 0;
        cmd.left = input.move_x < 0;
        cmd.right = input.move_x > 0;
        cmd.held = !!input.jump_held;
        cmd.speed = (uint8)(fabsf(input.move_x)*255);
        cmd.weapon = (uint8)game->run->weapon;
        if (net->pending_actions || net->pending_recipe)
        {
            net->action_tick = cmd.sequence;
            net->actions = net->pending_actions;
            net->recipe = net->pending_recipe;
            net->pending_actions = net->pending_recipe = 0;
        }
        cmd.action_tick = net->action_tick;
        cmd.actions = net->actions;
        cmd.recipe = net->recipe;
        cmd.slot = (uint8)game->run->hotbar_index;
        if (net->pending_say && net->say_wait <= 0)
        {
            net->say_tick = cmd.sequence;
            net->say_kind = net->pending_say;
            memcpy(net->say,net->pending_text,sizeof net->say);
            net->pending_say = 0;
            net->say_wait = TALK_WAIT + 0.3f;
            talk_expect(game);
        }
        cmd.say_tick = net->say_tick;
        cmd.say_kind = net->say_kind;
        memcpy(cmd.say,net->say,sizeof net->say);
        if (net->local)
        {
            net->inputs[cmd.sequence%INPUT_HISTORY] = cmd;
            ms_send(net->stream,&cmd);
            cooldown = game->dash_cooldown;
            network_predict(game,config,cmd);
            if (game->dash_cooldown > cooldown) net->dash_tick = cmd.sequence;
        }
#if !defined(__EMSCRIPTEN__)
        else network_host_tick(game,config,cmd);
#endif
    }
}

/* Top left, between the last two updates. */
static Vector2 network_guest_at(const GameState *game, const GameConfig *config, uint32 slot)
{
    const Multiplayer *net = &game->net;
    const Guest *g = &net->frame.guests[slot], *old = &net->previous[slot];
    float x = g->body.x, y = g->body.y;
    if (config->smooth_guests && net->local && old->id == g->id && fabsf(old->body.x-x)+fabsf(old->body.y-y) < 3)
    {
        x = old->body.x + (x-old->body.x)*net->blend;
        y = old->body.y + (y-old->body.y)*net->blend;
    }
    return vector2_make(x,y);
}

/* Everyone in view is drawn, until they stand so deep that nothing of the ones
   behind could show: more than CROWD_DEPTH within the same three pixels. Higher
   slots are in front. Tags move up out of each other's way; when a stack of tags
   is full, a number on top says how many more miners are there. */
#define CROWD_CELL  5           /* per tile */
#define CROWD_DEPTH 4
#define CROWD_TAGS  4
static void network_draw_players(const GameState *game, const GameConfig *config, float time)
{
    static uint16 taken[(LIGHT_MAX_H + 4) * CROWD_CELL][(LIGHT_MAX_W + 4) * CROWD_CELL];
    static uint16 seen[DELVE_PLAYERS], more[DELVE_PLAYERS];
    static uint8 buried[DELVE_PLAYERS];
    static Vector2 at[DELVE_PLAYERS], top_tag[DELVE_PLAYERS];
    const Multiplayer *net = &game->net;
    uint32 i, count = 0;
    memset(taken, 0, sizeof taken);
    for (i = DELVE_PLAYERS; i-- > 0;)
    {
        const Guest *g = &net->frame.guests[i];
        float x = g->body.x, y = g->body.y;
        uint16 *cell;
        if (!g->id || i == net->local) continue;
        if (x < game->light_x0-2 || x > game->light_x0+game->light_width ||
            y < game->light_y0-3 || y > game->light_y0+game->light_height) continue;
        at[count] = network_guest_at(game,config,i);
        x = at[count].x;
        y = at[count].y;
        cell = &taken[clamp_int32((int32)((y - (float)game->light_y0 + 3) * CROWD_CELL), 0, (LIGHT_MAX_H + 4) * CROWD_CELL - 1)]
                     [clamp_int32((int32)((x - (float)game->light_x0 + 2) * CROWD_CELL), 0, (LIGHT_MAX_W + 4) * CROWD_CELL - 1)];
        buried[count] = *cell == CROWD_DEPTH;
        *cell += !buried[count];
        seen[count++] = (uint16)i;
    }
    for (i = count; i-- > 0;)
    {
        Player p = net->frame.guests[seen[i]].body;
        if (buried[i]) continue;
        p.x = at[i].x;
        p.y = at[i].y;
        player_draw(game,&p,config,time,seen[i]);
    }
    if (!config->player_tags) return;
    memset(taken, 0, sizeof taken);
    memset(more, 0, sizeof more);
    for (i = 0; i < count; i++)
    {
        const char *label = TextFormat("P%u",seen[i]+!!net->frame.guests[0].id);
        int width = MeasureText(label,10), left = (int)((at[i].x+PLAYER_WIDTH*0.5f)*TILE_PIXELS)-width/2, top = (int)(at[i].y*TILE_PIXELS)-14, row;
        int32 x0 = (int32)(((float)left/TILE_PIXELS - (float)game->light_x0 + 2) * CROWD_CELL);
        int32 x1 = (int32)(((float)(left+width)/TILE_PIXELS - (float)game->light_x0 + 2) * CROWD_CELL);
        uint32 above = 0;                  /* one more than the tag in the way */
        for (row = 0; row < CROWD_TAGS; row++, top -= 13)
        {
            int32 y0 = (int32)(((float)top/TILE_PIXELS - (float)game->light_y0 + 3) * CROWD_CELL), x, y;
            int room = x0 >= 0 && y0 >= 0 && x1 < (LIGHT_MAX_W + 4) * CROWD_CELL && y0 + 3 < (LIGHT_MAX_H + 4) * CROWD_CELL;
            for (y = y0; room && y < y0 + 4; y++) for (x = x0; x <= x1; x++) if (taken[y][x]) { above = taken[y][x]; room = 0; }
            if (!room) continue;
            for (y = y0; y < y0 + 4; y++) for (x = x0; x <= x1; x++) taken[y][x] = (uint16)(i + 1u);
            text_shadow_draw(label,left,top,10,RAYWHITE);
            top_tag[i] = vector2_make((float)left+(float)width*0.5f,(float)top);
            break;
        }
        if (row == CROWD_TAGS && above) more[above-1u]++;
    }
    for (i = 0; i < count; i++)
    {
        const char *label;
        if (!more[i]) continue;
        label = TextFormat("+%u",more[i]);
        text_shadow_draw(label,(int)top_tag[i].x-MeasureText(label,10)/2,(int)top_tag[i].y-13,10,GOLD);
    }
}
