/* Exercise the same run, inventory and frame functions as the game, without a GPU. */
#include <assert.h>
#define DELVE_TEST_RUN
#define MARSHAL_STREAM_IMPLEMENTATION
#define MARSHAL_STREAM_USE_ZSTD
#define MARSHAL_STREAM_USE_UDP
#include "game.c"

static GameState world;

int main(void)
{
    GameState *g = &world;
    MarshalHandleHeader *h = config_create_default();
    GameConfig cfg = config_read(h);
    cfg.world_seed = 106;
    game_state_init(g, &cfg);
    run_create(g, &cfg);
    save_frame_close(g);
    RunState *r = g->run;
    Player *p = g->player;
    int32 start_hp = p->health;
    /* Onboarding: the slime to the left should never be behind a random cliff. */
    for (uint32 seed=1;seed<=6;seed++)
    {
        cfg.world_seed = (int32)seed;
        run_start(g,&cfg);
        assert(r->enemy_count == 1);
        int ground=g->surface_y[WORLD_WIDTH/2];
        for (int col=(int)g->enemies[0].x-1; col<=WORLD_WIDTH/2+3; col++)
        {
            assert(g->surface_y[col]==ground);
            /* Tunnels are carved after surface_y is set. Test the final tiles. */
            for (int row=ground;row<ground+3;row++) assert(world_tile_is_solid(g,col,row));
            assert(!world_tile_is_solid(g,col,ground-1));
        }
    }
    /* Deeper floors: seeds whose tunnels used to cut the entrance, or the ground under the first chest. */
    static const int32 CUT[] = { 555, 3515, 629, 3663, 1480, 3848, 1258, 2220 };
    for (uint32 i=0;i<ARRAY_COUNT(CUT)*4;i++)
    {
        cfg.world_seed = CUT[i/4];
        run_start(g,&cfg);
        r->floor = 2+i%4;
        floor_enter(g,&cfg);
        int ground=g->surface_y[WORLD_WIDTH/2];
        for (int col=WORLD_WIDTH/2-4; col<=WORLD_WIDTH/2+3; col++)
            for (int row=ground;row<ground+3;row++) assert(world_tile_is_solid(g,col,row));
        assert((int)shrine(g,0).y+1 == ground);
    }
    cfg.world_seed = 106;
    run_start(g,&cfg);
    /* A wisp warns of a shot that can arrive: in range, with no rock between. */
    {
        Vector2 me=player_center(p), from=vector2_make(me.x+10,me.y), aim;
        for (int col=(int)me.x-1; col<=(int)me.x+30; col++) world_tile_set(g,col,(int)me.y,TK_AIR);
        assert(wisp_aim(g,from,&aim) && aim.x==me.x && aim.y==me.y);
        assert(!wisp_aim(g,vector2_make(me.x+HOSTILE_RANGE+1,me.y),&aim));
        world_tile_set(g,(int)me.x+5,(int)me.y,TK_STONE);
        assert(!wisp_aim(g,from,&aim));
        run_start(g,&cfg);
    }
    for (int i = 0; i < 3; i++) {
        r->enemy_count = 1;
        g->enemies[0].kind = EK_SLIME;
        enemy_kill(g, 0);
    }
    assert(r->kills == 3 && p->health == start_hp + 1);
    assert(r->level == 2 && r->xp == 0);
    /* The trailhead is in reach at spawn; mining it gives a real first upgrade. */
    int x = WORLD_WIDTH/2 + 3, y = g->surface_y[x]-1;
    Vector2 loot = vector2_make(x + .5f, y + .5f);
    for (int i=0; i<30; ++i) local_tool_update(g, &cfg, loot, 1, 0, .03f);
    assert(world_tile_get(g,x,y) == TK_AIR && r->inventory[TK_COPPER] >= 3);
    /* A reachable swing should cleave two foes in the same arc without pixel hunting. */
    Vector2 pos = player_center(p);
    r->enemy_count = 2;
    for (int i=0; i<2; ++i) {
        Enemy *e = &g->enemies[i];
        e->x=pos.x+1+i; e->y=pos.y; e->width=1; e->height=1;
        e->health=4; e->kind=EK_SLIME;
    }
    local_tool_update(g,&cfg, vector2_make(pos.x+1.5f,pos.y+0.25f),1,0,.03f);
    assert(r->enemy_count == 0);
    /* At range the starter bow can hit a bat well outside melee reach. */
    p->attack_cooldown=0;
    r->enemy_count=1;
    Enemy *bat=&g->enemies[0];
    bat->kind=EK_BAT; bat->health=4; bat->x=pos.x+9; bat->y=pos.y-.3f;
    for (int i=0; i<12; ++i) world_tile_set(g,(int)pos.x+i,(int)pos.y,TK_AIR);
    local_tool_update(g,&cfg, vector2_make(bat->x+.2f,pos.y),1,0,.03f);
    assert(p->attack_cooldown > 0 && r->enemy_count == 1);
    assert(g->slash_time == 0.0f); /* arrow, not another slash */
    for (int i=0; i<10; i++) bolts_update(g,.033f);
    assert(!g->bolt_count && !r->enemy_count);
    /* Wings give exactly one extra jump before landing. */
    r->gear |= GEAR(WINGS);
    p->on_ground = 0; p->vy = 3;
    PlayerInput jump = {0,1,1};
    player_update(g, p, &cfg, jump, .016f);
    assert(p->vy < -10);
    p->vy = 3;
    player_update(g, p, &cfg, jump, .016f);
    assert(p->vy > 0);
    /* Open the remaining two caches and exercise the guardian's first volley. */
    for (uint32 i=1;i<3;i++) {
        Vector2 a = shrine(g,i);
        p->x = a.x - 2; p->y = a.y - 1;
        for (int j=0; j<10; j++) local_tool_update(g,&cfg,Vector2AddValue(a,.5f),1,0,.03f);
    }
    assert(r->seals == 3 && r->enemy_count == 1);
    for (int i=0; i<85; ++i) enemy_array_update(g,&cfg,.03f);
    assert(g->bolt_count >= 3);
    enemy_hit(g,0,500,0);
    assert(!g->bolt_count && r->wardens == 1 && r->seals == 4);
    assert(world_tile_get(g,r->portal_x,r->portal_y) == TK_PORTAL);
    /* The drill should cut a stone block within 0.3s, unlike the starting pick. */
    uint32 gold=r->gold, copper=r->inventory[TK_COPPER];
    assert(forge(g,DRILL));
    assert(!forge(g,DRILL));
    assert(r->gold == gold-4 && r->inventory[TK_COPPER] == copper-3);
    p->health=health_limit(r,&cfg);
    uint32 doses=r->tonics;
    drink(g,&cfg);
    assert(r->tonics==doses);
    p->health-=6;
    drink(g,&cfg);
    assert(r->tonics==doses-1 && p->health==health_limit(r,&cfg)-1);
    pos=player_center(p);
    x=(int)pos.x+1; y=(int)pos.y;
    world_tile_set(g,x,y,TK_STONE);
    for(int i=0;i<10;i++) local_tool_update(g,&cfg,vector2_make(x+.5f,y+.5f),1,0,.03f);
    assert(world_tile_get(g,x,y) == TK_AIR);
    /* Save/load: restore gear, level, opened gates and forged inventory. */
    uint32 level=r->level;
    assert(save_bind(g,g->save_bytes,g->save_size));
    assert(g->run->level==level && g->run->gear & GEAR(DRILL));
    run_start(g,&cfg);
    assert(!g->run->gear && g->run->level==1 && g->run->tonics==2);
    assert(!g->run->show_help); /* first run is guided by a compact objective */
    /* Digging through the entrance must not drill straight past the first room. */
    g->run->enemy_count=0;
    p->on_ground = 1;
    Vector2 room=shrine(g,1);
    p->y=room.y+1-p->height;
    pos=player_center(p);
    assert(!g->run->seals && world_tile_get(g,(int)pos.x,(int)room.y+1)==TK_PLANK);
    for(int i=0;i<20;i++) dig_down(g,&cfg,.03f);
    assert(world_tile_get(g,(int)pos.x,(int)room.y+1)==TK_PLANK);
    /* Both mix buses live in Marshal, rather than a second set of UI values. */
    assert(marshal_real32_root_get(h,"music_volume",-1,NULL) > 0);
    assert(marshal_real32_root_get(h,"sfx_volume",-1,NULL) > 0);
    /* A thumb aims from the player, never from the finger or camera. */
    p->x = 100.1f; p->y = 100.5f-p->height*.5f;
    for (int j=93;j<=107;j++) for(int i=93;i<=107;i++) world_tile_set(g,i,j,TK_AIR);
    /* Analog movement, deliberate upward jump, no repeated jump on jitter. */
    TouchInput move;
    move.held=0;
    move_stick_read(&move,vector2_make(6,-6),60,0);
    assert(move.move.x==0 && !(move.held & TB_RISE));
    move_stick_read(&move,vector2_make(-22,-10),60,0);
    assert(move.move.x<-.2f && move.move.x>-.6f && !(move.held & TB_RISE));
    move_stick_read(&move,vector2_make(80,-17),60,0);
    assert(move.move.x==1 && !(move.held & TB_RISE));
    move_stick_read(&move,vector2_make(42,-44),60,0);
    assert(move.move.x>.85f && (move.held & TB_RISE));
    move.held=0;
    move_stick_read(&move,vector2_make(0,-29),60,TB_RISE);
    assert(move.held & TB_RISE);
    move.held=0;
    move_stick_read(&move,vector2_make(0,-10),60,TB_RISE);
    assert(!(move.held & TB_RISE));
    Vector2 target, right = mine_direction(vector2_make(44,4),60);
    assert(right.x == 1 && right.y == 0);
    assert(!mine_target(g,mine_direction(vector2_make(4,-3),60),cfg.reach,&target));
    world_tile_set(g,101,100,TK_STONE);
    world_tile_set(g,103,100,TK_GOLD);
    assert(mine_target(g,right,cfg.reach,&target) && target.x == 101.5f);
    world_tile_set(g,101,100,TK_BEDROCK);
    assert(!mine_target(g,right,cfg.reach,&target));
    world_tile_set(g,101,100,TK_AIR);
    assert(!mine_target(g,right,2,&target));
    assert(mine_target(g,right,cfg.reach,&target) && target.x == 103.5f);
    world_tile_set(g,98,98,TK_IRON);
    assert(mine_target(g,mine_direction(vector2_make(-40,-40),60),cfg.reach,&target));
    assert(target.x==98.5f && target.y==98.5f);
    /* Once a block is selected, a mine-only action can't be stolen by a hitbox. */
    g->run->enemy_count=1;
    g->enemies[0].x=98; g->enemies[0].y=98; g->enemies[0].health=20;
    p->attack_cooldown=0;
    local_tool_update(g,&cfg,target,TOOL_MINE_ONLY,0,.03f);
    assert(p->attack_cooldown==0 && r->mine_x==98 && r->mine_y==98 && r->mine_progress>0);
    r->enemy_count=0;
    /* Straight down clears the second foot before drilling a deeper hole. */
    p->x = 100.8f; p->y = 102-p->height-.001f;
    world_tile_set(g,100,102,TK_DIRT);
    world_tile_set(g,101,102,TK_AIR);
    world_tile_set(g,101,103,TK_STONE);
    Vector2 straight = mine_direction(vector2_make(3,43),60);
    assert(mine_target(g,straight,cfg.reach,&target));
    assert(target.x==100.5f && target.y==102.5f);
    world_tile_set(g,100,102,TK_AIR);
    assert(mine_target(g,straight,cfg.reach,&target) && target.y==103.5f);
    /* Same stick: a slightly off-center enemy takes priority over rock behind it. */
    p->x = 100.1f; p->y = 100.5f-p->height*.5f;
    p->attack_cooldown=0; r->weapon=BLADE; r->enemy_count=1; r->mine_progress=0;
    g->camera.target=Vector2Scale(player_center(p),TILE_PIXELS);
    g->camera.offset=vector2_make(400,200);
    Enemy *foe=&g->enemies[0];
    foe->x=102; foe->y=100.38f; foe->width=foe->height=1; foe->health=30; foe->kind=EK_SLIME;
    assert(!stick_update(g,&cfg,right,.03f,&target));
    assert(foe->health==26 && g->stick_enemy==0 && g->slash_time>0);
    assert(!stick_update(g,&cfg,right,.03f,&target));
    assert(foe->health==26 && r->mine_progress==0); /* never dig between swings */
    p->attack_cooldown=0;
    stick_update(g,&cfg,right,.03f,&target);
    assert(foe->health==22);
    /* A wall on the line to an enemy must be mined, not attacked through. */
    p->attack_cooldown=0;
    stick_update(g,&cfg,vector2_make(0,0),.03f,&target);
    world_tile_set(g,101,100,TK_STONE);
    assert(stick_update(g,&cfg,right,.03f,&target));
    assert(g->stick_enemy==-1 && r->mine_x==101 && foe->health==22 && !p->attack_cooldown);
    /* Even a cleave triggered by a visible foe shouldn't hit the hidden one. */
    r->enemy_count=2;
    g->enemies[1]=*foe; g->enemies[1].x=100; g->enemies[1].y=99;
    Vector2 up=vector2_make(0,-1);
    foe->y=99.45f;
    stick_update(g,&cfg,up,.03f,&target);
    assert(g->stick_enemy==1 && g->enemies[1].health==18 && foe->health==22);
    r->enemy_count=1; foe->y=100; p->attack_cooldown=0;
    world_tile_set(g,101,100,TK_AIR);
    world_tile_set(g,103,100,TK_AIR);
    /* Distinguish an in-range enemy from an off-screen one and a distant one. */
    foe->x=106;
    g->camera.offset.x=100;
    stick_update(g,&cfg,right,.03f,&target);
    assert(g->stick_enemy==-1 && !g->bolt_count);
    g->camera.offset.x=900; foe->x=124;
    for (int i=101; i<=125; i++) world_tile_set(g,i,100,TK_AIR);
    stick_update(g,&cfg,right,.03f,&target);
    assert(g->stick_enemy==-1 && !g->bolt_count);
    foe->x=106;
    stick_update(g,&cfg,up,.03f,&target);
    assert(g->stick_enemy==-1 && !g->bolt_count);
    stick_update(g,&cfg,right,.03f,&target);
    assert(g->stick_enemy==0 && g->bolt_count==1 && g->bolts[0].kind==BOW && r->weapon==BLADE);
    for (int step=0;step<10;step++) bolts_update(g,.033f);
    assert(!g->bolt_count && foe->health==19);
    /* Release ends the lock. A new direction must not inherit combat cooldown. */
    p->attack_cooldown=0;
    Vector2 neutral=vector2_make(0,0);
    stick_update(g,&cfg,neutral,.03f,&target);
    assert(g->stick_enemy==-1 && !p->attack_cooldown);
    foe->x=102; foe->y=100; foe->health=1;
    world_tile_set(g,103,100,TK_STONE);
    r->mine_progress=0;
    stick_update(g,&cfg,right,.03f,&target);
    assert(!r->enemy_count && g->stick_enemy==-1);
    for(int frame=0;frame<6;frame++) assert(!stick_update(g,&cfg,right,.03f,&target));
    assert(!r->mine_progress); /* don't dig into the backdrop the instant a foe dies */
    for(int frame=0;frame<8;frame++) stick_update(g,&cfg,right,.03f,&target);
    assert(r->mine_x==103 && r->mine_progress>0);
    /* A deliberate turn to another block should mine immediately, though. */
    r->enemy_count=1; foe->health=1; p->attack_cooldown=0;
    stick_update(g,&cfg,right,.03f,&target);
    world_tile_set(g,100,99,TK_IRON);
    assert(stick_update(g,&cfg,up,.03f,&target) && r->mine_y==99 && r->mine_progress>0);
    /* Respect a chosen ranged weapon even in melee. Stay on the same enemy
       when the packed array moves it, but never inherit a dead enemy's slot. */
    world_tile_set(g,103,100,TK_AIR);
    stick_clear(g);
    r->weapon=PRISM; r->gear|=GEAR(ROD); p->attack_cooldown=0;
    r->enemy_count=3; foe->health=30; foe->x=106; foe->y=100;
    g->enemies[1]=*foe; g->enemies[1].x=97;
    g->enemies[2]=*foe; g->enemies[2].x=102;
    stick_update(g,&cfg,right,.03f,&target);
    assert(g->stick_enemy==2 && g->bolt_count==3 && g->bolts[1].kind==PRISM);
    enemy_remove(g,0);
    assert(g->stick_enemy==0 && g->enemies[0].x==102);
    enemy_remove(g,0);
    assert(g->stick_enemy==-1);
    stick_update(g,&cfg,right,.03f,&target);
    assert(g->stick_enemy==-1); /* remaining foe is behind our aim */
    g->bolt_count=0; r->weapon=BOW; p->attack_cooldown=0;
    stick_update(g,&cfg,vector2_make(-1,0),.03f,&target);
    assert(g->stick_enemy==0 && g->bolt_count==1 && g->bolts[0].velocity.x<0);
    /* No lock on an unlit target, even on a clear ray. */
    g->light_width=g->light_height=1; g->light_x0=97; g->light_y0=100;
    g->light[0][0][0]=g->light[0][0][1]=g->light[0][0][2]=0;
    p->attack_cooldown=0;
    stick_update(g,&cfg,vector2_make(-1,0),.03f,&target);
    assert(g->stick_enemy==-1 && !p->attack_cooldown);
    /* ---- building with the stick: the miner's body picks the tile ---- */
    {
        const float dt = 1/60.0f;
        const Vector2 below={0,1}, above={0,-1}, east={1,0}, down_east=Vector2Normalize(vector2_make(1,1)), up_east=Vector2Normalize(vector2_make(1,-1));
        PlayerInput still={0}, run_east={1,0,0};
        Vector2 at;
        run_start(g,&cfg);
        r->enemy_count=0; r->gear=0;
        r->hotbar_index=2;                      /* stone */
        #define ROOM() do { for (int j=70;j<=101;j++) for (int i=90;i<=130;i++) world_tile_set(g,i,j,j<100?TK_AIR:TK_DIRT); \
                            r->inventory[TK_STONE]=30; p->x=100.1f; p->y=100-p->height-.001f; p->vx=p->vy=0; p->on_ground=1; p->swing_timer=0; } while (0)
        /* Standing still there is no room under the feet. Climbing takes only jump and down. */
        ROOM();
        assert(!build_update(g,&cfg,below,dt,&at) && r->inventory[TK_STONE]==30);
        for (int frame=0;frame<240;frame++)
        {
            PlayerInput hop={0,p->on_ground,1};
            player_update(g,p,&cfg,hop,dt);
            build_update(g,&cfg,below,dt,&at);
            assert(!world_box_overlaps_solid(g,p->x,p->y,p->width,p->height));
        }
        int high=0;
        while (world_tile_get(g,100,99-high)==TK_STONE) high++;
        assert(high>=12 && r->inventory[TK_STONE]==30u-high);       /* one straight column, nothing beside it */
        /* A floor under a running miner, and no wall in the way. */
        ROOM();
        for (int j=100;j<=101;j++) for (int i=102;i<=130;i++) world_tile_set(g,i,j,TK_AIR);
        p->vx=5;
        for (int frame=0;frame<120;frame++)
        {
            player_update(g,p,&cfg,run_east,dt);
            build_update(g,&cfg,frame%2 ? east : down_east,dt,&at);
        }
        assert(p->x>115 && p->on_ground && fabsf(p->y+p->height-100)<.01f);
        assert(world_tile_get(g,(int)p->x+1,99)==TK_AIR);
        /* The same thumb on solid ground digs in nothing and lays nothing. */
        ROOM();
        build_update(g,&cfg,down_east,dt,&at);
        assert(r->inventory[TK_STONE]==30);
        /* A stair while walking. */
        ROOM();
        for (int frame=0;frame<90;frame++)
        {
            player_update(g,p,&cfg,run_east,dt);
            build_update(g,&cfg,up_east,dt,&at);
        }
        assert(p->y+p->height<95);
        /* Standing: one tap is one block, holding makes a wall three high. */
        ROOM();
        build_update(g,&cfg,east,dt,&at);
        assert(world_tile_get(g,101,99)==TK_STONE && r->inventory[TK_STONE]==29);
        build_update(g,&cfg,east,dt,&at);
        assert(r->inventory[TK_STONE]==29);
        for (int frame=0;frame<90;frame++) { player_update(g,p,&cfg,still,dt); build_update(g,&cfg,east,dt,&at); }
        assert(r->inventory[TK_STONE]==27 && world_tile_get(g,101,97)==TK_STONE);
        build_update(g,&cfg,above,dt,&at);
        assert(world_tile_get(g,100,97)==TK_STONE);     /* the wall carries a roof */
        /* Torches keep a distance. */
        ROOM();
        r->hotbar_index=0; r->inventory[TK_TORCH]=10;
        for (int frame=0;frame<90;frame++) { player_update(g,p,&cfg,run_east,dt); build_update(g,&cfg,east,dt,&at); }
        assert(r->inventory[TK_TORCH]<=8 && r->inventory[TK_TORCH]>=6);
        #undef ROOM
        /* Over the wire the direction survives, also at the edge of the world. */
        p->x=1; p->y=20;
        Vector2 far=build_aim(p,Vector2Normalize(vector2_make(-1,1)));
        assert(far.x>=0 && far.y>20 && far.y<WORLD_HEIGHT);
        far=Vector2Normalize(Vector2Subtract(far,player_center(p)));
        assert(fabsf(far.x+.7071f)<.01f && fabsf(far.y-.7071f)<.01f);
        /* Two quick pushes dash. One, a slow pair, or one to each side do not. */
        g->flick_time=0; g->stick_side=0;
        assert(!dash_flick(g,1,dt) && !dash_flick(g,1,dt) && !dash_flick(g,0,dt) && dash_flick(g,1,dt));
        assert(!dash_flick(g,0,dt) && !dash_flick(g,1,dt) && !dash_flick(g,0,dt) && !dash_flick(g,-1,dt));
        for (int frame=0;frame<30;frame++) assert(!dash_flick(g,0,dt));
        assert(!dash_flick(g,-1,dt));
        assert(!dash_flick(g,-.6f,dt) && !dash_flick(g,-1,dt));     /* it never came back to the middle */
    }
    /* The HUD reports loot by comparing counts: not the starting kit, not twice, and not across a restart. */
    g->title=0; g->notice_time=0;
    run_start(g,&cfg);
    r->mode=GM_DEAD; feedback_update(g,.1f);
    run_start(g,&cfg); feedback_update(g,.1f);
    for (uint32 i=0;i<ARRAY_COUNT(g->gains);i++) assert(g->gains[i].time<=0);
    r->inventory[TK_COPPER]+=2; feedback_update(g,.1f);
    r->inventory[TK_COPPER]+=1; feedback_update(g,.1f);
    int listed=0;
    for (uint32 i=0;i<ARRAY_COUNT(g->gains);i++)
        if (g->gains[i].time>0) { listed++; assert(g->gains[i].item==TK_COPPER && g->gains[i].count==3); }
    assert(listed==1 && g->notice_time<=0);
    r->gold=4; feedback_update(g,.1f);
    assert(strstr(g->notice,"Copper drill") && g->notice_time>0);
    g->notice_time=0; feedback_update(g,.1f);
    assert(g->notice_time<=0);     /* said once */
    /* ---- what makes a run its own: depths.h ---- */
    {
        uint32 met=0;
        for (uint32 i=0;i<60;i++)
        {
            int32 rx,ry;
            cfg.world_seed=(int32)(i*7919+3);
            run_start(g,&cfg);
            r->floor=1+i%6;
            floor_enter(g,&cfg);
            /* The three chests stand. */
            for (uint32 k=0;k<3;k++)
            {
                Vector2 at=shrine(g,k);
                assert(world_tile_get(g,(int32)at.x,(int32)at.y)==TK_CACHE);
                assert(at.x>8 && at.x<WORLD_WIDTH-8 && at.y<WORLD_HEIGHT-8);
            }
            /* The hidden room: an altar, and no way in without a pick. */
            assert(hidden_room_sealed(g,&rx,&ry));
            assert(rx>8 && rx<WORLD_WIDTH-8 && ry<WORLD_HEIGHT-8);
            for (int32 row=ry-ROOM_HIGH;row<=ry+1;row++)
                for (int32 col=rx-ROOM_HALF_WIDTH;col<=rx+ROOM_HALF_WIDTH;col++)
                    if (row==ry-ROOM_HIGH || row==ry+1 || abs(col-rx)==ROOM_HALF_WIDTH) assert(world_tile_is_solid(g,col,row));
            assert(altar_relic(g,rx,ry)==HIDDEN_ROOMS[hidden_room_kind(r)].relic);
            /* The stone in the second shrine points at it. */
            Vector2 hall=shrine(g,1);
            assert(world_tile_get(g,(int32)hall.x-3,(int32)hall.y)==TK_TABLET);
            assert(strstr(carving_text(g,(int32)hall.x-3,(int32)hall.y),"paces"));
            met|=1u<<floor_twist(r);
            assert(r->floor>1 || floor_twist(r)==TWIST_NONE);
        }
        assert(met==(1u<<TWIST_COUNT)-1);
    }
    /* A guardian leaves three different relics. One can be taken, once. */
    for (uint32 seed=1;seed<=15;seed++)
    {
        int32 at[4]; uint32 n=0, offers[3], before;
        cfg.world_seed=(int32)seed;
        run_start(g,&cfg);
        for (uint32 owned=0;owned<seed%9;owned++) r->gear|=RELIC((seed*5+owned)%RELIC_COUNT);
        before=r->gear;
        r->seals=3;
        warden_awaken(g);
        enemy_kill(g,r->enemy_count-1);
        assert(r->seals==4);
        int32 foot=r->portal_y+2;
        for (int32 col=(int32)p->x-20;col<(int32)p->x+20;col++)
            if (world_tile_get(g,col,foot)==TK_ALTAR) { assert(n<3); offers[n]=altar_relic(g,col,foot); at[n++]=col; }
        assert(n==3 && offers[0]!=offers[1] && offers[1]!=offers[2] && offers[0]!=offers[2]);
        for (uint32 i=0;i<3;i++) assert(offers[i]<RELIC_COUNT && !(before&RELIC(offers[i])));
        world_tile_set(g,at[1],foot,TK_AIR);
        altar_take(g,at[1],foot);
        assert(r->gear==(before|RELIC(offers[1])));
        assert(world_tile_get(g,at[0],foot)==TK_AIR && world_tile_get(g,at[2],foot)==TK_AIR);
    }
    /* With every relic owned an altar still pays. */
    r->gear|=RELICS_ALL;
    assert(altar_relic(g,50,50)==RELIC_COUNT);
    x=(int)r->gold;
    altar_take(g,50,50);
    assert(r->gold==(uint32)x+60);
    /* A floor from an older save keeps its chests where they were, and gets nothing else. */
    run_start(g,&cfg);
    r->floor=4;
    r->reserved[RESERVED_FORM]=0;
    assert((int)shrine(g,1).y==g->surface_y[WORLD_WIDTH/2]+15 && (int)shrine(g,2).y==g->surface_y[WORLD_WIDTH/2]+44);
    { int32 rx,ry; assert(!hidden_room(g,&rx,&ry) && floor_twist(r)==TWIST_NONE && floor_guardian(r)==GUARDIAN_WARDEN); }
    /* A chain pays more, ends by itself, and is lost to a blow. The Arena stone takes the neighbours along. */
    run_start(g,&cfg);
    r->enemy_count=0; r->spawn_timer=1000;
    for (int i=0;i<4;i++) enemy_add(g,EK_SLIME,p->x+6+(float)i*2,p->y,1,9);
    r->gear=RELIC(RELIC_ARENA);
    enemy_kill(g,0);
    assert(r->enemy_count==3 && g->chain==1);
    for (int i=0;i<8;i++) enemy_array_update(g,&cfg,.016f);
    assert(r->enemy_count==0 && g->chain==4);
    p->invulnerable_timer=0;
    player_damage(g,p,1,p->x);
    assert(g->chain==0);
    enemy_add(g,EK_SLIME,p->x+20,p->y,1,9);
    enemy_kill(g,0);
    for (int i=0;i<300;i++) enemy_array_update(g,&cfg,.016f);
    assert(g->chain==0);
    /* A heisenbug comes through rock, but not while it is looked at. */
    r->enemy_count=0; r->gear=0;
    enemy_add(g,EK_BUG,p->x+8,p->y+4,6,0);
    p->facing_left=0;
    for (int i=0;i<30;i++) enemy_array_update(g,&cfg,.016f);
    assert(fabsf(g->enemies[0].x-(p->x+8))<.01f);
    p->facing_left=1;
    for (int i=0;i<30;i++) enemy_array_update(g,&cfg,.016f);
    assert(g->enemies[0].x<p->x+7.5f);
    /* The Batch pick takes the vein, and only the vein. */
    r->enemy_count=0;
    r->gear=RELIC(RELIC_BATCH);
    for (int col=40;col<50;col++) for (int row=90;row<96;row++) world_tile_set(g,col,row,TK_STONE);
    for (int col=42;col<47;col++) world_tile_set(g,col,92,TK_COPPER);
    world_tile_set(g,47,93,TK_GOLD);
    world_tile_set(g,42,92,TK_AIR);
    vein_break(g,42,92,TK_COPPER);
    for (int col=42;col<47;col++) assert(world_tile_get(g,col,92)==TK_AIR);
    assert(world_tile_get(g,47,93)==TK_GOLD && world_tile_get(g,43,91)==TK_STONE);
    /* The log survives the run and pays for the next one. */
    g->found=0;
    for (uint32 i=0;i<LOG_PER_TONIC;i++) log_find(g,i*3);
    assert(!log_find(g,3));
    g->found=0;
    log_read(g);
    assert(log_count(g->found,0,LOG_COUNT)==LOG_PER_TONIC);
    run_start(g,&cfg);
    assert(r->tonics==3);
    { char path[512]; save_path_make(path,sizeof path,SAVE_FILE,".log"); remove(path); }
    g->found=0;
    assert(text_has_word("It is HandMade!","handmade") && !text_has_word("hand made","handmade"));
    cfg.world_seed=106;
    run_start(g,&cfg);
    /* No regression test should overwrite a real player's file. */
    assert(strcmp(SAVE_FILE, "delve_echoes.marshal") != 0);
    gain_xp(g,10000);
    assert(r->level == LEVEL_CAP && r->xp == 0);
    p->invulnerable_timer = 0;
    player_damage(g,p,200,p->x);
    assert(p->health==0 && r->mode==GM_DEAD);
    AppState app = {0};
    game_save_write(g,&app,1);
    save_storage_release(g);
    assert(game_save_load(g)==SAVE_SOURCE_LIVE);
    assert(g->run->level == LEVEL_CAP && g->run->mode == GM_DEAD);
    marshal_handle_free(h);
    save_storage_release(g);
    puts("Delve gameplay checks passed");
    return 0;
}
