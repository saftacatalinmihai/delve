/* Screen-space UI. Rectangles are shared between the painter, mouse and touch. */
static const Color INK = { 13, 19, 37, 238 }, IVORY = { 255, 242, 205, 255 };
static const Color MINT = { 103, 240, 199, 255 }, BRASS = { 248, 188, 86, 255 };
static const Color SLATE = { 150, 178, 205, 255 }, BORDER = { 64, 83, 110, 255 };

static void plaque(int x, int y, int w, int h, Color edge)
{
    DrawRectangle(x+3,y+4,w-6,h,color_make(7,8,24,115));
    DrawRectangle(x,y+3,w,h-6,edge);
    DrawRectangle(x+3,y,w-6,h,edge);
    DrawRectangle(x+2,y+3,w-4,h-6,INK);
    DrawRectangle(x+3,y+2,w-6,1,INK);
    DrawRectangle(x+3,y+h-3,w-6,1,INK);
    DrawRectangle(x+4,y+3,w-8,2,color_make(126,161,205,32));
}

static void jewel(int x, int y, int size, Color tint)
{
    DrawRectanglePro(rectangle_make(x,y,size,size),vector2_make(size*.5f,size*.5f),45,tint);
}

static void aligned(const char *text, int right, int y, int size, Color tint)
{
    DrawText(text,right-MeasureText(text,size),y,size,tint);
}

/* A key drawn as a key, so prompts read at a glance. Returns where the next text starts. */
static int keycap_width(const char *key, int size)
{
    return MeasureText(key,size)+size;
}

static int keycap(const char *key, int x, int y, int size, Color tint)
{
    int width = keycap_width(key,size), high = size+6;
    DrawRectangle(x+1,y-3,width-2,high,BORDER);
    DrawRectangle(x,y-2,width,high-2,BORDER);
    DrawRectangle(x+1,y-2,width-2,high-4,color_make(30,41,66,255));
    DrawText(key,x+size/2,y,size,tint);
    return x+width+size/2;
}

typedef struct { const char *key, *label; } Prompt;

static void prompts_draw(const Prompt *prompts, int count, int cx, int y, int size)
{
    int gap = size*2, width = -gap;
    for (int i=0;i<count;i++) width += keycap_width(prompts[i].key,size)+size/2+MeasureText(prompts[i].label,size)+gap;
    int x = cx-width/2;
    for (int i=0;i<count;i++)
    {
        x = keycap(prompts[i].key,x,y,size,IVORY);
        DrawText(prompts[i].label,x,y,size,SLATE);
        x += MeasureText(prompts[i].label,size)+gap;
    }
}

/* ---- what changed since the last frame ----
   Loot and forge messages come from comparing counts, so solo and co-op,
   chests and pickups all report through the same few lines. */
static void feedback_update(GameState *game, float dt)
{
    RunState *r = game->run;
    int playing = r->mode == GM_PLAYING;
    game->mode_time += dt;
    if (game->last_mode != r->mode)
    {
        game->last_mode = r->mode;
        game->mode_time = 0;
        game->forge_told = 0;
        game->seen_floor = 0;
    }
    if (game->title) return;
    if (playing) game->previous_best = r->best_score;
    game->floor_time += dt;
    if (game->seen_floor != r->floor)
    {
        /* A new floor or run: start counting from here. */
        if (!game->seen_floor)
        {
            memcpy(game->seen_items,r->inventory,sizeof game->seen_items);
            game->seen_gear = r->gear;
            game->seen_level = r->level;
        }
        game->seen_seals = r->seals;
        game->seen_chain = game->chain;
        game->chain_left = 0;
        game->hollow_heard = 0;
        game->seen_floor = r->floor;
        game->floor_time = 0;
    }
    for (uint32 i=0;i<ARRAY_COUNT(game->gains);i++) game->gains[i].time -= dt;
    for (uint32 item=0;item<ITEM_COUNT;item++)
    {
        uint32 now = r->inventory[item], before = game->seen_items[item];
        game->seen_items[item] = now;
        /* A party shares one inventory: a crowd would fill the list. */
        if (now <= before || !playing || (network_active(game) && game->net.count > 1)) continue;
        int slot = 0;
        for (int i=0;i<(int)ARRAY_COUNT(game->gains);i++)
        {
            if (game->gains[i].time > 0 && game->gains[i].item == item) { slot = i; break; }
            if (game->gains[i].time < game->gains[slot].time) slot = i;
        }
        if (game->gains[slot].time <= 0 || game->gains[slot].item != item) game->gains[slot].count = 0;
        game->gains[slot].item = (uint8)item;
        game->gains[slot].count += now-before;
        game->gains[slot].time = 2.6f;
    }
    /* A guest hears here what the host's own rules announce where they happen. */
    if (network_active(game) && game->net.local && playing)
    {
        if (r->seals != game->seen_seals && r->seals && r->seals < 3) announce(game,TextFormat("SEAL %u/3    +8 gold   +3 copper",r->seals));
        else if (r->seals != game->seen_seals && r->seals == 3)
        {
            const uint32 guardian = floor_guardian(r);
            announce(game,TextFormat("%s    %s",GUARDIANS[guardian].name,GUARDIANS[guardian].advice));
            sound_play(&game->sound,FX_BOSS);
            game->shake = .9f;
        }
        else if (r->seals != game->seen_seals && r->seals == 4) announce(game,"GUARDIAN FALLEN    +40 gold    Choose one relic");
        else if (r->level > game->seen_level) announce(game,TextFormat("LEVEL %u    +1 heart%s",r->level,r->level%2 ? "" : "   +1 damage"));
    }
    game->seen_seals = r->seals;
    game->seen_level = r->level;
    for (uint32 i=0;i<RELIC_COUNT && playing;i++)
    {
        if (!(r->gear & ~game->seen_gear & RELIC(i))) continue;
        announce(game,TextFormat("%s    %s",RELICS[i].name,RELICS[i].effect));
        game->notice_time = 5;
    }
    game->seen_gear = r->gear;
    game->chain_left -= dt;
    if (game->chain != game->seen_chain)
    {
        if (game->chain > game->seen_chain) game->chain_left = CHAIN_SECONDS;
        if (game->chain > game->seen_chain && game->chain/5 > game->seen_chain/5 && game->notice_time<=0)
            announce(game,TextFormat("CHAIN %u    A heart falls",game->chain/5*5));
        game->seen_chain = game->chain;
    }
    if (playing && !game->run->show_help && !game->forge_open) log_update(game,dt);
    /* Say once per run when a piece of gear comes within reach. */
    for (uint32 i=0;i<TONIC && playing && !game->forge_open && game->notice_time<=0;i++)
    {
        if ((game->forge_told & (1u<<i)) || !can_forge(r,i)) continue;
        game->forge_told |= 1u<<i;
        announce(game,TextFormat("Ready to forge    %s",RECIPES[i].name));
    }
}

/* Over the miner's head, where the eyes are in a fight. */
static void chain_draw(const GameState *game, Camera2D view)
{
    if (game->chain < 2 || game->chain_left <= 0) return;
    Vector2 at = GetWorldToScreen2D(vector2_make((game->player->x+.4f)*TILE_PIXELS,(game->player->y-1.1f)*TILE_PIXELS),view);
    const char *text = TextFormat("x%u",game->chain);
    float fresh = mrui_clampf((game->chain_left-CHAIN_SECONDS+.25f)*4,0,1);
    int size = 16+(int)(fresh*8), x = (int)at.x, y = (int)at.y-size-6;
    Color tint = game->chain >= 10 ? TARGET_RED : game->chain >= 5 ? BRASS : IVORY;
    text_shadow_draw(text,x-MeasureText(text,size)/2,y,size,tint);
    DrawRectangle(x-18,y+size+2,36,4,INK);
    DrawRectangle(x-17,y+size+3,(int)(34*game->chain_left/CHAIN_SECONDS),2,tint);
}

static void gains_draw(const GameState *game, int x, int y, int limit)
{
    for (int i=0;i<(int)ARRAY_COUNT(game->gains) && limit>0;i++)
    {
        float alpha = mrui_clampf(game->gains[i].time*2,0,1);
        uint8 item = game->gains[i].item;
        if (alpha <= 0) continue;
        const char *text = TextFormat("+%u %s",game->gains[i].count,TILE_INFO[item].name);
        DrawRectangle(x,y,MeasureText(text,10)+34,20,ColorAlpha(INK,alpha*.8f));
        DrawRectangle(x,y,2,20,ColorAlpha(BRASS,alpha));
        item_icon_draw(game,item,x+7,y+3,14,alpha);
        DrawText(text,x+27,y+5,10,ColorAlpha(IVORY,alpha));
        y += 23;
        limit--;
    }
}

/* Red edges that breathe slowly: noticeable without hiding the fight. */
static void low_health_draw(int w, int h, float time)
{
    int alpha = 46+(int)(sinf(time*4)*20), band = (int)(fminf(w,h)*.16f);
    Color edge = color_make(226,34,52,alpha), clear = color_make(226,34,52,0);
    DrawRectangleGradientV(0,0,w,band,edge,clear);
    DrawRectangleGradientV(0,h-band,w,band,clear,edge);
    DrawRectangleGradientH(0,0,band,h,edge,clear);
    DrawRectangleGradientH(w-band,0,band,h,clear,edge);
}

/* The next goal: a bobbing marker above it, or an arrow around the miner when it is off screen. */
static void objective_pointer_draw(const GameState *game, Camera2D view, Vector2 goal, int w, int h, float time)
{
    Color tint = game->run->seals<3 ? MINT : VIOLET;
    Vector2 from = GetWorldToScreen2D(Vector2Scale(player_center(game->player),TILE_PIXELS),view);
    Vector2 to = GetWorldToScreen2D(Vector2Scale(goal,TILE_PIXELS),view);
    int bob = (int)(sinf(time*5)*3);
    if (to.x>24 && to.x<w-24 && to.y>70 && to.y<h-100)
    {
        if (game->run->seals==3) return; /* the Warden needs no label */
        int x = (int)to.x, y = (int)to.y-(int)(TILE_PIXELS*view.zoom*1.9f)+bob;
        for (int i=0;i<6;i++) DrawRectangle(x-7+i,y-1+i*2,16-i*2,4,INK);
        for (int i=0;i<6;i++) DrawRectangle(x-6+i,y+i*2,12-i*2,2,tint);
        return;
    }
    Vector2 dir = Vector2Normalize(Vector2Subtract(to,from));
    Vector2 side = vector2_make(-dir.y,dir.x);
    float radius = fminf(w,h)*.23f+bob;
    Vector2 tip = Vector2Add(from,Vector2Scale(dir,radius)), back = Vector2Subtract(tip,Vector2Scale(dir,11));
    for (int pass=0;pass<2;pass++) for (int k=-1;k<=1;k+=2)
        DrawLineEx(tip,Vector2Add(back,Vector2Scale(side,k*9)),pass?3:7,pass?tint:INK);
}

#define BANNER_TIME 3.2f

static void floor_banner_draw(const GameState *game, int w, int h)
{
    float t = game->floor_time;
    uint32 twist = floor_twist(game->run);
    float until = twist ? BANNER_TIME+2 : BANNER_TIME;      /* two lines more to read */
    if (t >= until || game->run->mode != GM_PLAYING) return;
    float alpha = mrui_clampf(fminf(t*3,(until-t)*1.6f),0,1);
    int size = w<540 ? 20 : 30, cy = h*32/100;
    /* Small touch screens have buttons up there: use the ground below the miner. */
    if (game->touch_mode && (w<500 ? h<760 : w<680 && h<420)) cy = h*62/100;
    else if (twist && h<500) cy = h*23/100;     /* the lines more must not cover the miner */
    const char *name = FLOOR_NAMES[(game->run->floor-1)%ARRAY_COUNT(FLOOR_NAMES)];
    int half = MeasureText(name,size)/2+50, high = twist ? 116 : 72;
    DrawRectangleGradientH(w/2-half*2,cy-36,half*2,high,ColorAlpha(INK,0),ColorAlpha(INK,alpha*.75f));
    DrawRectangleGradientH(w/2,cy-36,half*2,high,ColorAlpha(INK,alpha*.75f),ColorAlpha(INK,0));
    if (twist)
    {
        mrui_draw_centered_text(TWISTS[twist].name,w/2,cy+36,w<540?12:16,ColorAlpha(MINT,alpha));
        mrui_draw_centered_text(TWISTS[twist].effect,w/2,cy+56,w<540?10:14,ColorAlpha(IVORY,alpha));
    }
    mrui_draw_centered_text(TextFormat("FLOOR %u",game->run->floor),w/2,cy-19,w<540?10:16,ColorAlpha(BRASS,alpha));
    mrui_draw_centered_text(name,w/2,cy+8,size,ColorAlpha(IVORY,alpha));
}

/* ---- field notes ---- */
enum { HELP_NONE, HELP_NOTES, HELP_LOG, HELP_PAGES };      /* RunState.show_help */

static const Prompt KEY_NOTES[] = {
    { "A D", "Walk, climb single steps" },  { "F", "Attack toward the cursor" },
    { "SPACE", "Jump, hold to go higher" }, { "Q", "Swap weapon" },
    { "X", "Dash through danger" },         { "E", "Drink a tonic, mend 5" },
    { "LMB", "Mine, strike, open chests" }, { "C", "Forge upgrades" },
    { "S", "Dig straight down" },           { "M", "Show the map" },
    { "1 - 4", "Pick a block" },            { "V", "Sound on or off" },
    { "SHIFT LMB", "Place that block" },    { "WHEEL", "Zoom" },
    { "T", "Talk to other players" },       { "G", "Write or clear a sign" },
    { "L", "The miner's log" },             { "H", "These notes" },
};
static const Prompt TOUCH_NOTES[] = {
    { "MOVE", "Drag to walk, up to jump" }, { "WEAPON", "Tap its name to swap" },
    { "AIM", "Dig, strike, open chests" },  { "HEAL", "Drink a tonic, mend 5" },
    { "BUILD", "AIM lays blocks instead" }, { "DASH", "Or flick MOVE twice" },
    { "CLIMB", "BUILD down, hold jump" },   { "FORGE", "Buy gear with ore, gold" },
    { "CHAT", "Talk, or leave a sign" },    { "?", "Show these notes" },
    { "MAP", "See where you have been" },   { "MUTE", "Sound on or off" },     /* last: see view_buttons_short */
};

static void notes_draw(const GameState *game, int w, int h)
{
    const Prompt *notes = game->touch_mode ? TOUCH_NOTES : KEY_NOTES;
    int count = game->touch_mode ? (int)ARRAY_COUNT(TOUCH_NOTES)-(view_buttons_short(w,h)?2:0) : (int)ARRAY_COUNT(KEY_NOTES);
    int columns = w>=640 ? 2 : 1, rows = count/columns, size = w>=760 && h>=500 ? 14 : 10;
    int tuning = !game->touch_mode && !network_active(game) && h>=460;
    int online = network_active(game) ? 18 : 0;         /* one line more */
    int extra = 100+(tuning?44:0)+online;
    int step = clamp_int32((h-20-extra)/rows,16,30);
    int width = (int)fminf(w-16,columns==2?(size==14?740:624):380), high = extra+rows*step;
    int x = (w-width)/2, y = (h-high)/2, column = (width-32)/columns;
    int key_width = 0;
    for (int i=0;i<count;i++) key_width = (int)fmaxf(key_width,keycap_width(notes[i].key,size));
    DrawRectangle(0,0,w,h,color_make(7,8,26,170));
    plaque(x,y,width,high,BRASS);
    DrawText("FIELD NOTES",x+16,y+14,20,BRASS);
    aligned(game->touch_mode ? "Tap for your log" : "H for your log    ESC to return",x+width-16,y+19,w<500?10:12,SLATE);
    DrawText(w<760 ? "3 seals, 1 guardian, 1 relic of 3, then the gate." :
             "Break three golden seals, slay the guardian, choose one relic, take the violet gate.",x+16,y+44,size==14?14:10,IVORY);
    if (online) DrawText("The mine goes on while you read: stay safe.",x+16,y+62,size,BRASS);
    DrawRectangle(x+16,y+66+online,width-32,1,BORDER);
    for (int i=0;i<count;i++)
    {
        /* Pairs sit side by side; one column lists the left halves first. */
        int col = columns==2 ? i%2 : 0, row = columns==2 ? i/2 : i%2 ? count/2+i/2 : i/2;
        int left = x+16+col*column, mid = y+76+online+row*step+step/2;
        keycap(notes[i].key,left+key_width-keycap_width(notes[i].key,size),mid-size/2,size,MINT);
        DrawText(notes[i].label,left+key_width+10,mid-size/2,size,IVORY);
    }
    if (!tuning) return;
    int foot = y+high-48;
    DrawRectangle(x+16,foot-4,width-32,1,BORDER);
    DrawText("LIVE TUNING",x+16,foot+6,10,BRASS);
    DrawText(columns==2 ? "TAB  All settings     RIGHT CLICK  Commands     F5  New floor" : "TAB  Settings    F5  New floor",x+100,foot+6,10,SLATE);
    if (columns==2) DrawText("CTRL + RIGHT CLICK  Tune what you point at     ALT + DRAG  Lantern or jump height",x+16,foot+24,10,SLATE);
}

/* ---- the miner's log ---- */
static void log_row(int x, int y, int width, int size, const char *name, const char *detail, int found, Color tint)
{
    int middle = y+size/2, left = x+14;
    if (found) jewel(x+4,middle,6,tint);
    else DrawRectangleLines(x+1,middle-3,6,6,BORDER);
    DrawText(name,left,y,size,found ? IVORY : SLATE);
    left += MeasureText(name,size)+size;
    if (left+MeasureText(detail,size) <= x+width) DrawText(detail,left,y,size,found ? SLATE : color_make(108,128,156,255));
}

static void log_draw(const GameState *game, int w, int h)
{
    uint64 found = game->found;
    int columns = w>=640 ? 2 : 1, rows = columns==2 ? 13 : 25, size = w>=1000 && h>=560 ? 14 : 10;
    int width = (int)fminf(w-16,columns==2 ? (size==14 ? 980 : 780) : 400), head = 44, foot = 24;
    int step = clamp_int32((h-16-head-foot)/rows,size+1,size+12), high = head+rows*step+foot;
    int x = (w-width)/2, y = (h-high)/2, column = (width-24)/columns, row = 0;
    uint32 total = log_count(found,0,LOG_COUNT), i;
    DrawRectangle(0,0,w,h,color_make(7,8,26,170));
    plaque(x,y,width,high,BRASS);
    DrawText(TextFormat("MINER'S LOG   %u / %u",total,(uint32)LOG_COUNT),x+16,y+14,w<420?14:20,BRASS);
    aligned(game->touch_mode ? "Tap to return" : "H or ESC to return",x+width-16,y+19,w<500?10:12,SLATE);
    int left = x+16, top = y+head, wide = column-16;
    for (i=0;i<RELIC_COUNT;i++,row++)
    {
        int known = log_has(found,LOG_RELIC+i), worn = has_relic(game->run,i);
        log_row(left,top+row*step,wide,size,known ? RELICS[i].name : "Unknown relic",known ? RELICS[i].effect : "",known,worn ? MINT : RELICS[i].color);
        if (worn) DrawRectangle(left-6,top+row*step,2,size,MINT);
    }
    if (columns==2) { left += column; row = 0; }
    for (i=0;i<ODD_COUNT;i++,row++)
    {
        int known = log_has(found,LOG_ODDITY+i);
        log_row(left,top+row*step,wide,size,known ? ODDITIES[i].name : "?",ODDITIES[i].hint,known,PINK);
    }
    /* The rest as one mark each: enough to see what is missing. */
    static const struct { const char *name; uint32 first, count; } groups[] = {
        { "Guardians slain", LOG_GUARDIAN, GUARDIAN_COUNT }, { "Floors that bend a rule", LOG_TWIST, TWIST_COUNT-1 },
        { "Hidden rooms", LOG_ROOM, ROOM_COUNT }, { "Carved stones read", LOG_CARVING, CARVING_COUNT },
    };
    for (i=0;i<ARRAY_COUNT(groups);i++,row++)
    {
        int at = top+row*step+size/2, right = left+wide-4;
        DrawText(groups[i].name,left,top+row*step,size,IVORY);
        for (uint32 k=0;k<groups[i].count;k++)
            jewel(right-(int)(groups[i].count-1-k)*(size-1),at,size/2+1,log_has(found,groups[i].first+k) ? BRASS : BORDER);
    }
    if (columns==2) log_row(left,top+row*step,wide,size,"Green mark: a relic you hold now","",1,MINT);
    uint32 more = LOG_PER_TONIC-total%LOG_PER_TONIC;
    mrui_draw_centered_text(total==LOG_COUNT ? "Nothing left to find. Go and make something by hand." :
                            TextFormat("%u more for another tonic at the start of every solo run",more),w/2,y+high-13,size,MINT);
}

/* ---- end of a run ---- */
#define DEAD_PAUSE .9f      /* a fight's last presses must not skip the summary */

static void summary_draw(const GameState *game, int w, int h)
{
    static const char *const tips[] = {
        "Drink a tonic before a fight turns, not after.",
        "Dash passes straight through fire.",
        "The Copper drill more than doubles digging speed.",
        "A higher level means more hearts. Ore gives XP too.",
        "Wisps carry crystal. The Prism rod wants two.",
        "Torches keep a way home visible.",
        "The carved stone in the second shrine knows a secret.",
        "Kill again within a few seconds: chains pay, and drop hearts.",
        "A heisenbug cannot move while you face it.",
        "Rock that rings hollow is worth digging.",
        "A sign can say more than you think.",
    };
    const RunState *r = game->run;
    const char *names[] = { "FLOOR", "LEVEL", "KILLS", "GUARDIANS", "TIME" };
    int seconds = (int)r->run_time, score = (int)game_score(game);
    int width = (int)fminf(w-20,460), high = 250, x = (w-width)/2, y = (h-high)/2;
    int size = width<440 ? 10 : 14;
    float in = mrui_clampf(game->mode_time*2.5f,0,1);
    DrawRectangle(0,0,w,h,color_make(24,7,24,(int)(185*in)));
    if (in < 1) return;
    plaque(x,y,width,high,TARGET_RED);
    mrui_draw_centered_text("FALLEN",w/2,y+34,40,IVORY);
    for (int i=0;i<5;i++)
    {
        int cx = x+width*(2*i+1)/10;
        uint32 value = i==0 ? r->floor : i==1 ? r->level : i==2 ? r->kills : r->wardens;
        mrui_draw_centered_text(i==4 ? TextFormat("%d:%02d",seconds/60,seconds%60) : TextFormat("%u",value),cx,y+82,20,IVORY);
        mrui_draw_centered_text(names[i],cx,y+102,10,SLATE);
    }
    DrawRectangle(x+16,y+120,width-32,1,BORDER);
    int record = (uint32)score > game->previous_best;
    mrui_draw_centered_text(TextFormat("SCORE %d",score),w/2,y+142,20,BRASS);
    mrui_draw_centered_text(record ? "NEW BEST" : TextFormat("Best %u",r->best_score),w/2,y+164,size,record?MINT:SLATE);
    mrui_draw_centered_text(tips[(r->run_seed+r->kills)%ARRAY_COUNT(tips)],w/2,y+189,size,SLATE);
    if (game->mode_time < DEAD_PAUSE) return;
    plaque(w/2-110,y+high-44,220,32,BRASS);
    mrui_draw_centered_text(game->touch_mode ? "TAP TO DESCEND AGAIN" : "R    DESCEND AGAIN",w/2,y+high-28,14,IVORY);
}

static void title_draw(const GameState *game, int w, int h, float time)
{
    /* Thick cut-stone letters with warm strata, a bevel and a deep blue extrusion. */
    static const char *const logo[] = {
        "######..#######.###.....###...###.#######",
        ".##.###..##...#..##......##...##...##...#",
        ".##..##..##......##......##...##...##....",
        ".##..##..#####...##......##...##...#####.",
        ".##..##..##......##......###.###...##....",
        ".##.###..##...#..##...#...#####....##...#",
        "######..#######.#######....###....#######",
    };
    int scale = clamp_int32((int)fminf(w/49,h/40), 4, 14);
    int top = h/5 - scale*3, cx = w/2;
    DrawRectangleGradientV(0,0,w,h/2,color_make(5,9,27,178),color_make(10,18,37,8));
    DrawRectangleGradientV(0,h/2,w,h/2,color_make(6,12,24,8),color_make(6,9,22,238));
    for (int pass=0; pass<3; pass++)
        for (int j=0; j<7; j++) for (int i=0; logo[j][i]; i++)
        {
            if (logo[j][i]=='.') continue;
            int x = cx-41*scale/2+i*scale, y = top + scale*j;
            int d = scale/3;
            if (pass==0) DrawRectangle(x-d,y-d,scale+2*d,scale+4*d,color_make(19,22,45,255));
            if (pass==1) DrawRectangle(x,y+d,scale,scale+d,color_make(138,66,44,255));
            if (pass==2)
            {
                int grit = (int)(hash_tile(i,j,57)%10);
                DrawRectangle(x,y,scale,scale,color_make(255-grit,248-j*14-grit,196-j*24-grit,255));
                if (!j || logo[j-1][i]=='.') DrawRectangle(x,y,scale,d,IVORY);
                if (!i || logo[j][i-1]=='.') DrawRectangle(x,y,d,scale,color_make(255,244,184,80));
            }
        }
    int label_y = top+scale*8+16;
    int fs = scale>=10 ? 20 : 14;
    const char *name = "E C H O E S    B E L O W";
    int half = MeasureText(name,fs)/2;
    plaque(cx-half-28,label_y-16,half*2+56,32,BRASS);
    mrui_draw_centered_text(name,cx,label_y,fs,IVORY);
    jewel(cx-half-15,label_y,7,MINT);
    jewel(cx+half+15,label_y,7,MINT);
    int y = h*77/100;
    int resume = game->run->run_time > 0 && game->run->mode == GM_PLAYING;
    plaque(cx-119,y-25,238,50,BRASS);
    mrui_draw_centered_text(resume ? "CONTINUE" : "BEGIN DESCENT",cx,y,20,IVORY);
    int sway = (int)(sinf(time*3)*4);
    jewel(cx-96+sway,y,8,BRASS);
    jewel(cx+96-sway,y,8,BRASS);
    mrui_draw_centered_text(resume ? TextFormat("Floor %u    Level %u    %u gold",game->run->floor,game->run->level,game->run->gold) :
                            game->touch_mode ? "Tap to start" : "Click or press ENTER",cx,y+45,12,resume?MINT:SLATE);
    if (h>530) mrui_draw_centered_text(w<500?"Break the seals. Slay the guardian.":"Break three seals.   Slay the guardian.   Take a relic, then the gate.",cx,y+84,w<500?12:16,IVORY);
}

static Rectangle forge_row(int w, int h, int slot)
{
    int width = (int)fminf(w-20,592), step = clamp_int32((h-108)/RECIPE_COUNT,26,52);
    return rectangle_make((w-width)/2,(h-RECIPE_COUNT*step)/2+18+slot*step,width,step-3);
}

static Rectangle forge_panel(int w, int h)
{
    Rectangle first = forge_row(w,h,0), last = forge_row(w,h,RECIPE_COUNT-1);
    return rectangle_make(first.x-8,first.y-69,first.width+16,last.y+last.height-first.y+110);
}

static Rectangle forge_close(int w, int h)
{
    Rectangle panel = forge_panel(w,h);
    return rectangle_make(panel.x+panel.width-46,panel.y+4,44,40);
}

static void forge_draw(const GameState *game, int w, int h)
{
    const RunState *r = game->run;
    Rectangle first = forge_row(w,h,0), last = forge_row(w,h,RECIPE_COUNT-1), panel = forge_panel(w,h);
    int x = (int)first.x, y = (int)first.y, width = (int)first.width;
    int narrow = width<490, low = first.height<39;
    DrawRectangle(0,0,w,h,color_make(7,8,26,170));
    plaque((int)panel.x,(int)panel.y,(int)panel.width,(int)panel.height,BRASS);
    DrawText("FIELD FORGE",x+8,y-58,20,IVORY);
    int right = x+width-10;
    if (game->touch_mode)
    {
        Rectangle box = forge_close(w,h);
        Vector2 c = vector2_make(box.x+box.width/2,box.y+box.height/2);
        for (int k=-1;k<=1;k+=2) DrawLineEx(vector2_make(c.x-6,c.y-6*k),vector2_make(c.x+6,c.y+6*k),3,IVORY);
        right -= 42;
    }
    aligned(TextFormat("%u GOLD",r->gold),right,y-56,16,BRASS);
    DrawText(TextFormat("Copper %u    Iron %u    Crystal %u    Plank %u    Tonics %u",r->inventory[TK_COPPER],r->inventory[TK_IRON],
                        r->inventory[TK_CRYSTAL],r->inventory[TK_PLANK],r->tonics),x+8,y-28,narrow||low?10:14,SLATE);
    for (int i=0; i<RECIPE_COUNT; i++)
    {
        const Recipe *recipe = &RECIPES[i];
        Rectangle row = forge_row(w,h,i);
        int mid = (int)(row.y+row.height/2), size = narrow||low ? 12 : 16;
        int owned = r->gear & GEAR(i), active = game->recipe == i, ready = can_forge(r,i);
        DrawRectangleRec(row,active ? color_make(47,58,79,255) : ready ? color_make(36,43,60,255) : color_make(25,34,56,255));
        if (ready || owned) DrawRectangle((int)row.x,(int)row.y,3,(int)row.height,owned?MINT:BRASS);
        if (active) DrawRectangleLinesEx(row,2,owned ? MINT : ready ? BRASS : SLATE);
        int left = x+(low?10:narrow?38:50), icon = narrow ? 18 : 24;
        float dim = ready || owned ? 1 : .55f;
        if (!low)
        {
            if (i==TONIC) heart_draw(x+(narrow?12:15),mid-9,18,ColorAlpha(PINK,dim));
            else item_icon_draw(game,recipe->ore,x+12,mid-icon/2,icon,dim);
        }
        DrawText(recipe->name,left,mid-(low?6:16),size,ready||owned||active ? IVORY : SLATE);
        if (!low) DrawText(recipe->effect,left,mid+4,narrow?10:12,SLATE);
        int edge = x+width-12, line = mid-size/2;
        if (owned) { aligned("EQUIPPED",edge,line,size,MINT); continue; }
        /* Show what you have beside what it takes; the part you lack is red. */
        if (recipe->gold)
        {
            const char *gold = TextFormat("%ug",recipe->gold);
            aligned(gold,edge,line,size,r->gold>=recipe->gold ? BRASS : TARGET_RED);
        }
        if (recipe->count)
            aligned(TextFormat("%s  %u/%u",TILE_INFO[recipe->ore].name,r->inventory[recipe->ore],recipe->count),
                    edge-size*3,line,size,r->inventory[recipe->ore]>=recipe->count ? IVORY : TARGET_RED);
    }
    int foot = (int)(last.y+last.height)+17;
    static const Prompt keys[] = { { "UP DOWN", "Browse" }, { "ENTER", "Forge" }, { "C", "Return" } };
    if (game->notice_time>0) mrui_draw_centered_text(game->notice,w/2,foot,14,BRASS);
    else if (low) mrui_draw_centered_text(RECIPES[game->recipe].effect,w/2,foot,12,MINT);
    else if (game->touch_mode) mrui_draw_centered_text("Tap to forge",w/2,foot,12,MINT);
    else prompts_draw(keys,ARRAY_COUNT(keys),w/2,foot-6,narrow?10:12);
}

static void forge_input(GameState *game,int w,int h, Vector2 mouse, int click)
{
    if (IsKeyPressed(KEY_DOWN)) game->recipe = (game->recipe+1)%RECIPE_COUNT;
    if (IsKeyPressed(KEY_UP)) game->recipe = (game->recipe+RECIPE_COUNT-1)%RECIPE_COUNT;
    if (IsKeyPressed(KEY_ENTER)) forge(game,game->recipe);
    for (int i=0;i<RECIPE_COUNT;i++)
    {
        if (!CheckCollisionPointRec(mouse,forge_row(w,h,i))) continue;
        if (click || (!game->touch_mode && Vector2LengthSqr(GetMouseDelta()) > 0)) game->recipe = i;
        if (click) forge(game,i);
        return;
    }
    /* A near miss inside the panel should not close it. */
    if (click && (!CheckCollisionPointRec(mouse,forge_panel(w,h)) ||
                  (game->touch_mode && CheckCollisionPointRec(mouse,forge_close(w,h))))) game->forge_open = 0;
}

static Vector2 objective_at(const GameState *game)
{
    const RunState *r = game->run;
    for (int i=0;i<3;i++)
    {
        Vector2 a = shrine(game,i);
        if (world_tile_get(game,(int)a.x,(int)a.y)==TK_CACHE) return Vector2AddValue(a,.5f);
    }
    for (uint32 i=0;i<r->enemy_count;i++)
        if (game->enemies[i].kind == EK_WARDEN) return vector2_make(game->enemies[i].x+1,game->enemies[i].y+1);
    return vector2_make(r->portal_x+1,r->portal_y+1);
}

/* Keep the corners and health readable at every camera zoom. */
static void combat_marker_draw(const Enemy *foe, Camera2D view)
{
    Vector2 center = GetWorldToScreen2D(Vector2Scale(enemy_center(foe),TILE_PIXELS),view);
    int cx = (int)roundf(center.x), cy = (int)roundf(center.y);
    int rx = (int)ceilf(foe->width*TILE_PIXELS*view.zoom*.5f)+4;
    int ry = (int)ceilf(foe->height*TILE_PIXELS*view.zoom*.5f)+4;
    for (int sx=-1;sx<=1;sx+=2) for (int sy=-1;sy<=1;sy+=2)
    {
        int x = cx+sx*rx, y = cy+sy*ry;
        int left = sx>0 ? x-6 : x, top = sy>0 ? y-6 : y;
        DrawRectangle(left-1,y-1,10,4,INK);
        DrawRectangle(x-1,top-1,4,10,INK);
        DrawRectangle(left,y,8,2,TARGET_RED);
        DrawRectangle(x,top,2,8,TARGET_RED);
    }
    if (foe->kind != EK_WARDEN)
    {
        const char *hp = TextFormat("%d",foe->health);
        int width = MeasureText(hp,10)+19;
        int x = cx-width/2, y = cy-ry-18;
        DrawRectangle(x,y,width,15,INK);
        heart_draw(x+3,y+3,9,TARGET_RED);
        DrawText(hp,x+15,y+3,10,IVORY);
    }
}

static void hud_draw(const GameState *game, const GameConfig *config, Camera2D view, int w, int h, float time, Vector2 direction, Vector2 move, int mining)
{
    if (game->title) { title_draw(game,w,h,time); return; }
    const Player *p = game->player;
    const RunState *r = game->run;
    int compact = w < 840 || h<540, tiny = w<540;
    int max_hp = health_limit(r, config);
    int depth = (int)(p->y+p->height)-game->surface_y[clamp_int32((int)p->x,0,WORLD_WIDTH-1)];
    Vector2 goal = objective_at(game), delta = Vector2Subtract(goal,player_center(p));
    int low = health_is_low(game,config), modal = game->forge_open || r->show_help || r->mode==GM_DEAD;
    int distance = (int)Vector2Length(delta);
    int width = w<340 ? 156 : compact ? 172 : 256;
    int side = compact ? 8 : 18, bar = width-24, x = side+12;
    int beat = low && sinf(time*8)>0;
    if (low) low_health_draw(w,h,time);
    int32 stone_x, stone_y;     /* what a stone says stands where the pointer would */
    if (!modal && !stone_near(game,player_center(p),&stone_x,&stone_y)) objective_pointer_draw(game,view,goal,w,h,time);
    plaque(side,side,width,compact ? 60 : 83,low ? TARGET_RED : BORDER);
    int y = side+10;
    if (compact || max_hp>12)
    {
        heart_draw(x-beat,y-beat,15+2*beat,HEART_COLOR);
        DrawText(TextFormat("%d / %d",p->health,max_hp),x+22,y,14,IVORY);
        if (compact) aligned(TextFormat("%ug",r->gold),x+bar,y,14,BRASS);
    }
    else for (int i=0;i<max_hp;i++) heart_draw(x+i*19,y,16,i<p->health ? HEART_COLOR : color_make(78,57,79,255));
    y+=21;
    DrawText(TextFormat("LV %u",r->level),x,y,compact?12:16,MINT);
    aligned(r->level==LEVEL_CAP?"MAX":TextFormat("%u / %u XP",r->xp,level_cost(r)),x+bar,y,compact?12:14,IVORY);
    y+=compact?16:19;
    DrawRectangle(x,y,bar,5,BORDER);
    DrawRectangle(x,y,r->level==LEVEL_CAP?bar:(int)(bar*r->xp/level_cost(r)),5,MINT);
    if (!compact)
    {
        DrawText(TextFormat("%u GOLD",r->gold),x,y+11,12,BRASS);
        aligned(TextFormat("%u KILLS    %dm",r->kills,depth>0?depth:0),x+bar,y+11,12,SLATE);
    }
    width = w<340?138:tiny?146:compact?212:270;
    x = w-width-side;
    plaque(x,side,width,compact?60:83,BORDER);
    y = side+10;
    DrawText(tiny ? TextFormat("FLOOR %u",r->floor) : TextFormat("%02u   %s",r->floor,FLOOR_NAMES[(r->floor-1)%ARRAY_COUNT(FLOOR_NAMES)]),x+11,y,compact?12:18,IVORY);
    y+=compact?20:26;
    int label = tiny?10:compact?12:16;
    DrawText(r->seals<3 ? "SEALS" : r->seals==3 ? "GUARDIAN" : "GATE OPEN",x+11,y,label,BRASS);
    if (r->seals<3) for (int i=0;i<3;i++)
    {
        /* Beside the word, or beside the floor number where the distance needs the room. */
        int jx = tiny ? x+width-17-(2-i)*13 : x+11+MeasureText("SEALS",label)+label+i*(label+3), jy = y+label/2-(tiny?19:0);
        jewel(jx,jy,label*2/3+2,BORDER);
        jewel(jx,jy,label*2/3-1,i<(int)r->seals ? BRASS : color_make(30,41,66,255));
    }
    aligned(TextFormat("%dm",distance),x+width-37,y,compact?12:16,MINT);
    Vector2 dir = Vector2Normalize(delta), center=vector2_make(x+width-19,y+6);
    Vector2 normal = vector2_make(dir.y,-dir.x);
    Vector2 tip = Vector2Add(center,Vector2Scale(dir,8));
    DrawLineEx(Vector2Subtract(center,Vector2Scale(dir,8)),tip,2,MINT);
    for(int k=-1;k<=1;k+=2) DrawLineEx(tip,Vector2Add(center,Vector2Scale(normal,k*6)),2,MINT);
    if (!compact) DrawText(game->touch_mode && r->seals<3 ? "Drag AIM toward the chest" : r->seals==0 ? "Hold LMB on the sun chest" : r->seals<3 ? "Follow the arrow   /   S to dig" : r->seals==3 ? "Dodge the fire, strike the eye" : "Take a relic, then the violet gate",x+11,y+23,12,SLATE);
    if (game->show_map && !(game->touch_mode && view_buttons_short(w,h)))       /* no button there to close it */
    {
        /* Under the objective, and under what else fills the narrow screens' right side. */
        int top = side+(compact?60:83)+12;
        if (game->touch_mode && w<680) top = w<500 ? 184 : 130;
        else if (w<540) top = 115;      /* the Warden's health */
        minimap_draw(game,w,top,time);
    }
    if (!game->touch_mode)
    {
        DrawRectangleGradientV(0,h-140,w,140,color_make(9,12,24,0),color_make(9,12,24,242));
        if (!compact)
        {
            plaque(side,h-86,222,58,BORDER);
            DrawText(WEAPON_NAMES[r->weapon],keycap("Q",side+12,h-76,14,IVORY),h-77,16,IVORY);
            int thirsty = low && r->tonics;
            DrawText(TextFormat("Tonic x%u",r->tonics),keycap("E",side+12,h-51,12,thirsty && beat ? TARGET_RED : IVORY),h-51,12,r->tonics?PINK:SLATE);
            int dash_x = keycap("X",side+128,h-51,12,IVORY);
            DrawText("Dash",dash_x,h-51,12,game->dash_cooldown>0 ? SLATE : MINT);
            if (game->dash_cooldown>0) DrawRectangle(dash_x,h-37,(int)(MeasureText("Dash",12)*(1-game->dash_cooldown/1.15f)),2,MINT);
            int ready=0;
            for(int i=0;i<TONIC;i++) ready |= can_forge(r,i);
            plaque(w-side-222,h-86,222,58,ready ? BRASS : BORDER);
            DrawText(ready?"Forge upgrade":"Field forge",keycap("C",w-side-210,h-76,14,IVORY),h-77,16,ready?BRASS:IVORY);
            DrawText(TextFormat("Cu %u  Fe %u  Crystal %u",r->inventory[TK_COPPER],r->inventory[TK_IRON],r->inventory[TK_CRYSTAL]),w-side-210,h-52,14,IVORY);
        }
        else if (!tiny) DrawText(TextFormat("Q  %s    E  x%u",WEAPON_NAMES[r->weapon],r->tonics),10,h-62,12,IVORY);
        /* Teach the controls at first, then leave the view clear. */
        static const Prompt all[] = { { "A D", "Move" }, { "SPACE", "Jump" }, { "LMB", "Mine" }, { "S", "Dig down" },
                                      { "F", "Attack" }, { "SHIFT", "Place" }, { "M", "Map" }, { "H", "Help" } };
        static const Prompt some[] = { { "A D", "Move" }, { "F", "Fire" }, { "X", "Dash" }, { "S", "Dig" },
                                       { "C", "Forge" }, { "H", "Help" } };
        static const Prompt few[] = { { "C", "Forge" }, { "M", "Map" }, { "H", "Help" } };
        if (r->run_time > 120 || tiny) prompts_draw(few+!compact,2+compact,w/2,h-19,compact?10:12);
        else if (compact) prompts_draw(some,ARRAY_COUNT(some),w/2,h-18,10);
        else prompts_draw(all,ARRAY_COUNT(all),w/2,h-20,12);
    }
    int hide_slots = quick_slots_hidden(game,direction,w,h);
    for(uint32 i=0;!hide_slots && i<HOTBAR_COUNT;i++)
    {
        Rectangle cell=hotbar_slot_rect(i,w,h,game->touch_mode);
        int size=(int)cell.width, left=(int)cell.x, top=(int)cell.y;
        uint8 item=HOTBAR_ITEMS[i];
        plaque(left,top,size,size,r->hotbar_index==i ? BRASS : BORDER);
        item_icon_draw(game,item,left+size*.22f,top+size*.17f,size*.56f,r->inventory[item] ? 1 : .35f);
        DrawText(TextFormat("%u",i+1),left+4,top+4,10,SLATE);
        aligned(TextFormat("%u",r->inventory[item]),left+size-5,top+size-14,10,IVORY);
    }
    if (game->touch_mode)
    {
        touch_controls_draw(game,config,w,h,direction,move,mining);
        if (r->run_time < 10 && !r->seals && !r->kills && !game->forge_open &&
            game->notice_time<=0 && !game->touch_held && game->floor_time>=BANNER_TIME && (w>=720 || (h>=600 && !game->show_map)) && r->mode==GM_PLAYING)
        {
            int cy = w>=720 && (compact || w>=850) ? 37 : w<500 ? 262 : 212;
            plaque(w/2-130,cy-13,260,26,BORDER);
            mrui_draw_centered_text("Push up to jump   /   AIM to dig or fight",w/2,cy,12,IVORY);
        }
    }
    if (r->seals==3)
    {
        for(uint32 i=0;i<r->enemy_count;i++) if (game->enemies[i].kind==EK_WARDEN)
        {
            /* Below the buttons on a portrait phone, never over them. Where the miner stands right there: in the objective. */
            int cy = game->touch_mode && w<500 ? 286 : game->touch_mode && w<680 ? 160 : compact ? 83 : 42;
            int cx = game->show_map && w>=500 && w<680 ? (int)fminf(w/2,w-277) : w/2;
            int health = game->enemies[i].health, limit = warden_health(r), enraged = health < limit/2;
            if (game->touch_mode && w<680 && (w>=500 || h<660))
            {
                DrawRectangle(x+11,side+48,width-22,5,BORDER);
                DrawRectangle(x+11,side+48,(width-22)*health/limit,5,enraged ? TARGET_RED : VIOLET);
                continue;
            }
            plaque(cx-117,cy-17,234,37,enraged ? TARGET_RED : BORDER);
            const char *name = GUARDIANS[floor_guardian(r)].name;
            mrui_draw_centered_text(enraged ? TextFormat("%s   ENRAGED",name) : name,cx,cy-4,14,IVORY);
            DrawRectangle(cx-106,cy+7,212,5,BORDER);
            DrawRectangle(cx-106,cy+7,212*health/limit,5,enraged ? TARGET_RED : VIOLET);
            DrawRectangle(cx,cy+6,1,7,IVORY);
        }
    }
    if (!modal)
    {
        floor_banner_draw(game,w,h);
        chain_draw(game,view);
        /* Clear of the party's size and, on touch screens, the small view buttons. */
        int beside = game->touch_mode && compact && w>=680;
        gains_draw(game,beside?208:game->touch_mode && w>=500 && w<680 && h<420?85:side,!game->touch_mode ? (compact?96:132) : w<500 ? (h<700 ? 302 : 310) : w<680 ? 145 : beside ? 130 : 238,compact?3:4);
    }
    if (!game->forge_open && game->notice_time>0 && r->mode==GM_PLAYING)
    {
        int size = compact?12:16, length = MeasureText(game->notice,size);
        int cy = game->touch_mode && w>=680 && length+36 < w-440 && (compact || r->seals!=3) ? 37 : game->touch_mode && w<500 && h<700 ? h*62/100 : h*7/10;
        plaque(w/2-length/2-12,cy-15,length+24,31,BRASS);
        mrui_draw_centered_text(game->notice,w/2,cy,size,IVORY);
    }
    if (r->show_help == HELP_NOTES) notes_draw(game,w,h);
    if (r->show_help == HELP_LOG) log_draw(game,w,h);
    if (game->forge_open) forge_draw(game,w,h);
    if (r->mode==GM_DEAD) summary_draw(game,w,h);
}
