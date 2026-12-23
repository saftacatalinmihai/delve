/* Desktop co-op, included by game.c. Simulate all players on the host. The
   client runs only collision/movement against its last confirmed terrain. */
static PlayerInput command_movement(Command cmd, uint32 processed)
{
    PlayerInput input;
    input.move_x = (float)!!cmd.right - (float)!!cmd.left;
    input.jump_pressed = cmd.jump > processed && cmd.jump <= cmd.sequence;
    input.jump_held = !!cmd.held;
    return input;
}

static void guest_spawn(GameState *game, uint32 slot, const GameConfig *config)
{
    Guest *g = &game->net.frame.guests[slot];
    player_reset_at_spawn(game, &g->body, slot);
    g->body.health = config->max_health;
    g->tool.x = g->tool.y = -1;
    g->tool.progress = 0;
}

static void network_publish(GameState *game, const GameConfig *config)
{
    Multiplayer *net = &game->net;
    NetFrame *f = &net->frame;
    RunState *r = game->run;
    f->guests[0].id = 1;
    f->guests[0].body = *game->player;
    f->guests[0].tool = (Tool){r->mine_x,r->mine_y,r->mine_progress,r->hotbar_index};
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
    ms_publish(net->stream,f);
}

static void network_host_tick(GameState *game, const GameConfig *config, Command local)
{
    Multiplayer *net = &game->net;
    RunState *run = game->run;
    uint32 slot;
    int descend;
    net->count = 1;
    run->run_time += NET_DT;
    player_update(game,game->player,config,command_movement(local,local.sequence-1),NET_DT);
    local_tool_update(game,config,local.aim,local.use,local.place,NET_DT);
    descend = player_touches_portal(game,game->player);
    for (slot = 1; slot < DELVE_PLAYERS; slot++)
    {
        Guest *g = &net->frame.guests[slot];
        Command cmd;
        uint32 session = ms_input(net->stream,slot,&cmd);
        if (net->sessions[slot] != session)
        {
            net->sessions[slot] = session;
            *g = (Guest){0};
            if (session)
            {
                g->id = 2 + net->next_id++;
                guest_spawn(game,slot,config);
            }
        }
        if (!session) continue;
        net->count++;
        if (!isfinite(cmd.aim.x) || !isfinite(cmd.aim.y) ||
            cmd.aim.x < 0 || cmd.aim.x >= WORLD_WIDTH || cmd.aim.y < 0 || cmd.aim.y >= WORLD_HEIGHT)
        {
            cmd.aim = player_center(&g->body);
            cmd.use = 0;
        }
        g->tool.slot = cmd.slot % HOTBAR_COUNT;
        player_update(game,&g->body,config,command_movement(cmd,g->processed),NET_DT);
        tool_update(game,&g->body,&g->tool,config,cmd.aim,cmd.use,cmd.place,NET_DT);
        if (cmd.sequence > g->processed) g->processed = cmd.sequence;
        if (player_touches_portal(game,&g->body)) descend = 1;
    }
    if (descend)
    {
        run->floor++;
        player_heal(game->player,3,config->max_health);
        floor_enter(game,config);
        run->portal_flash = 1;
    }
    enemy_array_update(game,config,NET_DT);
    pickup_array_update(game,config,NET_DT);
    if (game->player->health <= 0)
    {
        player_reset_at_spawn(game, game->player, 0);
        game->player->health = config->max_health;
        run->mine_progress = 0;
    }
    for (slot = 1; slot < DELVE_PLAYERS; slot++)
    {
        Guest *g = &net->frame.guests[slot];
        if (g->id && g->body.health <= 0) guest_spawn(game,slot,config);
    }
    network_publish(game,config);
}

/* Never point the game at received metadata. Check indices and bounds before
   copying into locally created Marshal allocations. */
static int frame_valid(const NetFrame *f)
{
    uint32 i;
    const uint8 *tiles = (const uint8 *)f->tiles;
    if (!f->floor || !f->guests[0].id || f->enemy_count > ENEMY_MAX || f->pickup_count > PICKUP_MAX ||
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
    return 1;
}

static void network_predict(GameState *game, const GameConfig *config, Command cmd)
{
    if (!config->predict_moves) return;
    game->predicting = 1;
    player_update(game,game->player,config,command_movement(cmd,cmd.sequence-1),NET_DT);
    game->predicting = 0;
}

static int network_receive(GameState *game, GameConfig *config)
{
    Multiplayer *net = &game->net;
    MsStats stats = ms_stats(net->stream);
    const NetFrame *f = ms_latest(net->stream);
    const Guest *self;
    RunState *r = game->run;
    uint32 i;
    int reset;
    if (!f || !stats.slot)
    {
        net->applied = net->sequence = net->jump = 0;
        net->jump_pressed = 0;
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
    net->local = stats.slot;
    net->applied = stats.tick;
    net->blend = 0;
    memcpy(net->previous,reset ? f->guests : net->frame.guests,sizeof net->previous);
    memcpy(net->frame.guests,f->guests,sizeof f->guests);
    net->frame.epoch = f->epoch;
    net->count = 0;
    for (i = 0; i < DELVE_PLAYERS; i++) if (f->guests[i].id) net->count++;
    r->run_seed = f->seed;
    r->floor = f->floor;
    r->gold = f->gold;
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
    memcpy(game->surface_y,f->surface_y,sizeof f->surface_y);
    memcpy(game->tiles,f->tiles,sizeof f->tiles);
    if (reset)
    {
        memset(game->explored,0,WORLD_WIDTH*WORLD_HEIGHT);
        game->camera.target = Vector2Scale(player_center(&self->body),TILE_PIXELS);
        game->minimap_timer = 0;
        game->particle_count = 0;
        r->portal_flash = 1;
    }
    if (game->player->health > self->body.health) game->hurt_flash = 1;
    *game->player = self->body;
    if (!reset && self->processed <= net->sequence && net->sequence-self->processed < INPUT_HISTORY)
        for (i = self->processed; i < net->sequence; i++)
            network_predict(game,config,net->inputs[(i+1)%INPUT_HISTORY]);
    return 1;
}

static void network_step(GameState *game, const GameConfig *config, PlayerInput input,
                         Vector2 aim, int use, int place, float dt)
{
    Multiplayer *net = &game->net;
    net->jump_pressed |= input.jump_pressed;
    net->accumulator += dt;
    net->blend = fminf(1,net->blend+dt/NET_DT);
    while (net->accumulator >= NET_DT)
    {
        Command cmd = {0};
        net->accumulator -= NET_DT;
        cmd.sequence = ++net->sequence;
        if (net->jump_pressed) net->jump = cmd.sequence;
        net->jump_pressed = 0;
        cmd.jump = net->jump;
        cmd.aim = aim;
        cmd.left = input.move_x < 0;
        cmd.right = input.move_x > 0;
        cmd.held = !!input.jump_held;
        cmd.use = !!use;
        cmd.place = !!place;
        cmd.slot = (uint8)game->run->hotbar_index;
        if (net->local)
        {
            net->inputs[cmd.sequence%INPUT_HISTORY] = cmd;
            ms_send(net->stream,&cmd);
            network_predict(game,config,cmd);
        }
        else network_host_tick(game,config,cmd);
    }
}

static void network_draw_players(const GameState *game, const GameConfig *config, float time)
{
    const Multiplayer *net = &game->net;
    uint32 i;
    for (i = 0; i < DELVE_PLAYERS; i++)
    {
        const Guest *g = &net->frame.guests[i], *old = &net->previous[i];
        Player p;
        if (!g->id || i == net->local) continue;
        p = g->body;
        if (p.x < game->light_x0-2 || p.x > game->light_x0+game->light_width ||
            p.y < game->light_y0-3 || p.y > game->light_y0+game->light_height) continue;
        if (config->smooth_guests && net->local && old->id == g->id && fabsf(old->body.x-p.x)+fabsf(old->body.y-p.y) < 3)
        {
            p.x = old->body.x + (p.x-old->body.x)*net->blend;
            p.y = old->body.y + (p.y-old->body.y)*net->blend;
        }
        player_draw(game,&p,config,time,i);
        if (config->player_tags)
        {
            const char *label = TextFormat("P%u",i+1);
            text_shadow_draw(label,(int)((p.x+p.width*0.5f)*TILE_PIXELS)-MeasureText(label,10)/2,
                             (int)(p.y*TILE_PIXELS)-14,10,RAYWHITE);
        }
    }
}
