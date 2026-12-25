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
    mrui_draw_centered_text("ENTER   /   CLICK   /   TAP",cx,y+45,12,SLATE);
    if (h>530) mrui_draw_centered_text(w<500?"Break the seals. Defeat the Warden.":"Break three seals.   Slay the Warden.   Take the gate.",cx,y+84,w<500?12:16,IVORY);
}

static Rectangle forge_row(int w, int h, int slot)
{
    int width = (int)fminf(w-20,592), step = clamp_int32((h-108)/RECIPE_COUNT,26,52);
    return rectangle_make((w-width)/2,(h-RECIPE_COUNT*step)/2+18+slot*step,width,step-3);
}

static void forge_draw(const GameState *game, int w, int h)
{
    const RunState *r = game->run;
    Rectangle first = forge_row(w,h,0), last = forge_row(w,h,RECIPE_COUNT-1);
    int x = (int)first.x, y = (int)first.y, width = (int)first.width;
    int small = width<490 || first.height<39;
    DrawRectangle(0,0,w,h,color_make(7,8,26,170));
    plaque(x-8,y-69,width+16,(int)(last.y+last.height)-y+110,BRASS);
    DrawText("FIELD FORGE",x+8,y-58,20,IVORY);
    aligned(TextFormat("%u GOLD",r->gold),x+width-10,y-57,16,BRASS);
    DrawText(TextFormat("Cu %u    Fe %u    Crystal %u    Plank %u    Tonics %u",r->inventory[TK_COPPER],r->inventory[TK_IRON],
                        r->inventory[TK_CRYSTAL],r->inventory[TK_PLANK],r->tonics),x+8,y-28,small?10:14,SLATE);
    for (int i=0; i<RECIPE_COUNT; i++)
    {
        const Recipe *recipe = &RECIPES[i];
        Rectangle row = forge_row(w,h,i);
        int mid = (int)(row.y+row.height/2);
        int owned = r->gear & GEAR(i), active = game->recipe == i, ready = can_forge(r,i);
        Color col = owned ? MINT : ready ? BRASS : SLATE;
        DrawRectangleRec(row,active ? color_make(47,58,79,255) : color_make(25,34,56,255));
        if (active) DrawRectangleLinesEx(row,2,col);
        if (!small)
        {
            if (i==TONIC) heart_draw(x+15,mid-9,18,PINK);
            else item_icon_draw(game,recipe->ore,x+12,mid-12,24,1);
        }
        int left = x+(small?7:50);
        DrawText(recipe->name,left,mid-(small?7:16),small?12:16,IVORY);
        if (!small) DrawText(recipe->effect,left,mid+4,12,SLATE);
        const char *cost = recipe->count ? TextFormat("%u %s   %ug",recipe->count,TILE_INFO[recipe->ore].name,recipe->gold) : TextFormat("%ug",recipe->gold);
        aligned(owned ? "EQUIPPED" : cost,x+width-12,mid-7,small?12:16,col);
    }
    int foot = (int)(last.y+last.height)+17;
    if (game->notice_time>0) mrui_draw_centered_text(game->notice,w/2,foot,14,BRASS);
    else if (small) mrui_draw_centered_text(RECIPES[game->recipe].effect,w/2,foot,12,MINT);
    else mrui_draw_centered_text(game->touch_mode ? "Tap to forge    /    Tap outside to close" : "UP / DOWN   Browse       ENTER   Forge       C   Return",w/2,foot,14,MINT);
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
    if (click) game->forge_open = 0;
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

static void hud_draw(const GameState *game, const GameConfig *config, int w, int h, float time, Vector2 direction, Vector2 move, int mining)
{
    if (game->title) { title_draw(game,w,h,time); return; }
    const Player *p = game->player;
    const RunState *r = game->run;
    int compact = w < 840 || h<540, tiny = w<540;
    int max_hp = health_limit(r, config);
    int depth = (int)(p->y+p->height)-game->surface_y[clamp_int32((int)p->x,0,WORLD_WIDTH-1)];
    Vector2 delta = Vector2Subtract(objective_at(game),player_center(p));
    int distance = (int)Vector2Length(delta);
    int width = compact ? 172 : 256;
    int side = compact ? 8 : 18, bar = width-24, x = side+12;
    plaque(side,side,width,compact ? 60 : 83,BORDER);
    int y = side+10;
    if (compact || max_hp>12)
    {
        heart_draw(x,y,15,HEART_COLOR);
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
    width = tiny?146:compact?212:270;
    x = w-width-side;
    plaque(x,side,width,compact?60:83,BORDER);
    y = side+10;
    DrawText(tiny ? TextFormat("FLOOR %u",r->floor) : TextFormat("%02u   %s",r->floor,FLOOR_NAMES[(r->floor-1)%ARRAY_COUNT(FLOOR_NAMES)]),x+11,y,compact?12:18,IVORY);
    y+=compact?20:26;
    DrawText(r->seals<3? TextFormat(tiny ? "SEALS %u/3" : "SEALS   %u / 3",r->seals) : r->seals==3 ? "WARDEN" : "GATE OPEN",x+11,y,tiny?10:compact?12:16,BRASS);
    aligned(TextFormat("%dm",distance),x+width-37,y,compact?12:16,MINT);
    Vector2 dir = Vector2Normalize(delta), center=vector2_make(x+width-19,y+6);
    Vector2 normal = vector2_make(dir.y,-dir.x);
    Vector2 tip = Vector2Add(center,Vector2Scale(dir,8));
    DrawLineEx(Vector2Subtract(center,Vector2Scale(dir,8)),tip,2,MINT);
    for(int k=-1;k<=1;k+=2) DrawLineEx(tip,Vector2Add(center,Vector2Scale(normal,k*6)),2,MINT);
    if (!compact) DrawText(game->touch_mode && r->seals<3 ? "Drag AIM toward the chest" : r->seals==0 ? "Hold LMB on the sun chest" : r->seals<3 ? "Follow the arrow   /   S to dig" : r->seals==3 ? "Dodge the fire, strike the eye" : "Step into the violet gate",x+11,y+23,12,SLATE);
    if (game->show_map)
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
            DrawText(TextFormat("Q   %s",WEAPON_NAMES[r->weapon]),side+12,h-77,18,IVORY);
            DrawText(TextFormat("E  Tonic x%u",r->tonics),side+12,h-52,14,PINK);
            DrawText("X  Dash",side+140,h-52,14,game->dash_cooldown>0 ? SLATE : MINT);
            int ready=0;
            for(int i=0;i<TONIC;i++) ready |= can_forge(r,i);
            plaque(w-side-222,h-86,222,58,ready ? BRASS : BORDER);
            DrawText(ready?"C   Forge upgrade":"C   Field forge",w-side-210,h-77,18,BRASS);
            DrawText(TextFormat("Cu %u  Fe %u  Crystal %u",r->inventory[TK_COPPER],r->inventory[TK_IRON],r->inventory[TK_CRYSTAL]),w-side-210,h-52,14,IVORY);
        }
        else if (!tiny) DrawText(TextFormat("Q  %s    E  x%u",WEAPON_NAMES[r->weapon],r->tonics),10,h-62,12,IVORY);
        const char *hint = tiny?"F attack   C forge   H help": compact?"A D move    F fire    X dash    S dig    C forge    H help":"A D   Move      SPACE   Jump      LMB   Mine      S   Dig down      F   Attack      SHIFT   Place      M   Map      H   Help";
        mrui_draw_centered_text(hint,w/2,h-13,compact?10:14,SLATE);
    }
    /* The bottom edge of the aim ray can pass behind the quick slots. */
    int hide_slots = game->touch_mode && direction.y > .45f && h < 570 && w >= 500;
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
        touch_controls_draw(game,config->mute,w,h,direction,move,mining);
        if (r->run_time < 7 && !r->seals && !r->kills && !game->forge_open &&
            game->notice_time<=0 && !game->touch_held && (w>=720 || (h>=600 && !game->show_map)) && r->mode==GM_PLAYING)
        {
            int cy = w>=720 && (compact || w>=850) ? 37 : 212;
            plaque(w/2-130,cy-13,260,26,BORDER);
            mrui_draw_centered_text("Push up to jump   /   AIM to dig or fight",w/2,cy,12,IVORY);
        }
    }
    if (r->seals==3)
    {
        for(uint32 i=0;i<r->enemy_count;i++) if (game->enemies[i].kind==EK_WARDEN)
        {
            int cy=compact?83:42;
            plaque(w/2-117,cy-17,234,37,BORDER);
            mrui_draw_centered_text("HOLLOW WARDEN",w/2,cy-4,14,IVORY);
            DrawRectangle(w/2-106,cy+7,212,5,BORDER);
            DrawRectangle(w/2-106,cy+7,212*game->enemies[i].health/warden_health(r),5,VIOLET);
        }
    }
    if (!game->forge_open && game->notice_time>0 && r->mode==GM_PLAYING)
    {
        int size = compact?12:16, length = MeasureText(game->notice,size);
        int cy = game->touch_mode && w>=680 && length+36 < w-440 ? 37 : h*7/10;
        plaque(w/2-length/2-12,cy-15,length+24,31,BRASS);
        mrui_draw_centered_text(game->notice,w/2,cy,size,IVORY);
    }
    if (r->show_help)
    {
        int size = w>=760 ? 16 : w>=492 ? 12 : 10;
        int top = h/2 - HELP_LINE_COUNT*12;
        plaque(w/2-350,top-52,700,HELP_LINE_COUNT*24+68,BORDER);
        mrui_draw_centered_text("FIELD NOTES    /    H to return",w/2,top-25,20,BRASS);
        for(uint32 i=0;i<HELP_LINE_COUNT;i++) mrui_draw_centered_text(HELP_LINES[i],w/2,top+i*24+8,size,IVORY);
    }
    if (game->forge_open) forge_draw(game,w,h);
    if (r->mode==GM_DEAD)
    {
        DrawRectangleGradientV(0,0,w,h,color_make(29,9,28,125),INK);
        mrui_draw_centered_text("FALLEN",w/2,h*.33f,56,IVORY);
        mrui_draw_centered_text(TextFormat("Floor %u    Level %u    %u kills    %u wardens",r->floor,r->level,r->kills,r->wardens),w/2,h*.46f,16,MINT);
        mrui_draw_centered_text(TextFormat("SCORE %u     BEST %u",game_score(game),r->best_score),w/2,h*.55f,22,BRASS);
        mrui_draw_centered_text(game->touch_mode?"Tap to start again":"R    New descent",w/2,h*.68f,20,IVORY);
    }
}
