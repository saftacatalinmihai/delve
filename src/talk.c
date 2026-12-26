/* Talking, included by game.c before multiplayer.c: what the host does with an
   order, the text field, and how lines and signs look. */
static Vector2 network_guest_at(const GameState *game, const GameConfig *config, uint32 slot);

/* ---- host ---- */
static int sign_tile_free(const GameState *game, int32 x, int32 y)
{
    uint8 kind;
    if (x < 0 || x >= WORLD_WIDTH || y < 0 || y >= WORLD_HEIGHT - 1) return 0;
    kind = world_tile_get(game, x, y);
    return (kind == TK_AIR || kind == TK_TRUNK || kind == TK_LEAVES) && world_tile_is_solid(game, x, y + 1);
}

/* The sign this miner stands at, or NULL. Writing changes it instead of adding one. */
static TalkSign *sign_near(GameState *game, const Player *p)
{
    TalkSign *best = NULL;
    float x = p->x + p->width * 0.5f, y = p->y + p->height - 0.5f, closest = 1.3f;
    uint32 i;
    for (i = 0; i < TALK_SIGNS; i++)
    {
        TalkSign *s = &game->talk.signs[i];
        float d = fmaxf(fabsf((float)s->x + 0.5f - x), fabsf((float)s->y + 0.5f - y));
        if (s->text[0] && d < closest) { closest = d; best = s; }
    }
    return best;
}

/* At the feet, next to them on an edge, or on the ground below a jump. */
static int sign_spot(const GameState *game, const Player *p, int32 *x, int32 *y)
{
    static const int32 aside[3] = { 0, -1, 1 };
    int32 middle = (int32)floorf(p->x + p->width * 0.5f), feet = (int32)floorf(p->y + p->height - 0.05f), i;
    *y = feet;
    for (i = 0; i < 3; i++)
    {
        *x = middle + aside[i];
        if (sign_tile_free(game, *x, feet)) return 1;
    }
    *x = middle;
    for (*y = feet; *y < feet + 8 && !world_tile_is_solid(game, middle, *y); (*y)++)
        if (sign_tile_free(game, middle, *y)) return 1;
    return 0;
}

/* Where this miner's sign stands or would go. */
static int sign_place(GameState *game, const Player *p, int32 *x, int32 *y)
{
    const TalkSign *sign = sign_near(game, p);
    if (!sign) return sign_spot(game, p, x, y);
    *x = sign->x;
    *y = sign->y;
    return 1;
}

static TalkSign *sign_at(Talk *t, int32 x, int32 y)
{
    uint32 i;
    for (i = 0; i < TALK_SIGNS; i++) if (t->signs[i].text[0] && t->signs[i].x == x && t->signs[i].y == y) return &t->signs[i];
    return NULL;
}

/* The tile was good when it was chosen. With a filter in between, that may be a second ago. */
static void sign_put(GameState *game, int32 x, int32 y, uint32 owner, const char *text)
{
    Talk *t = &game->talk;
    TalkSign *sign = sign_at(t, x, y), *oldest = NULL, *own = NULL, *vacant = NULL;
    uint32 i, mine = 0;
    if (!text[0])
    {
        if (sign) sign_remove(t, sign);
        return;
    }
    if (!sign)
    {
        if (!sign_tile_free(game, x, y)) return;
        for (i = 0; i < TALK_SIGNS; i++)
        {
            TalkSign *s = &t->signs[i];
            if (!s->text[0]) { if (!vacant) vacant = s; continue; }
            if (!oldest || s->serial < oldest->serial) oldest = s;
            if (s->owner != owner) continue;
            mine++;
            if (!own || s->serial < own->serial) own = s;
        }
        sign = mine >= TALK_OWN_SIGNS ? own : vacant ? vacant : oldest;
        sign->x = (int16)x;
        sign->y = (int16)y;
    }
    sign->owner = owner;
    memset(sign->text, 0, sizeof sign->text);
    snprintf(sign->text, sizeof sign->text, "%s", text);
    sign->serial = ++t->serial;
}

static void sign_write(GameState *game, const Player *p, uint32 owner, const char *text)
{
    int32 x, y;
    if (sign_place(game, p, &x, &y)) sign_put(game, x, y, owner, text);
}

static void say(Talk *t, uint32 slot, const char *text)
{
    TalkLine *line = &t->lines[t->said++ % TALK_LINES];
    if (!text[0]) { t->said--; return; }
    memset(line, 0, sizeof *line);
    line->slot = (uint16)slot;
    snprintf(line->text, sizeof line->text, "%s", text);
    line->serial = ++t->serial;
}

static uint32 talk_guest(const GameState *game, uint32 slot) { return slot ? game->net.frame.guests[slot].id : 1u; }

static void talk_carry_out(GameState *game, const TalkOrder *order)
{
    if (order->kind == TALK_SIGN) sign_put(game, order->x, order->y, order->guest, order->text);
    else if (order->guest == talk_guest(game, order->slot)) say(&game->talk, order->slot, order->text);
}

/* Like a dash, an order counts once: in the first tick that has it. */
static void talk_order(GameState *game, uint32 slot, const Command *cmd, uint32 processed)
{
    Multiplayer *net = &game->net;
    TalkOrder order = {0};
    int32 x = 0, y = 0;
    if (cmd->say_tick <= processed || cmd->say_tick > cmd->sequence) return;
    if (net->talk_wait[slot] > 0 || net->talk_budget < 1.0f) return;
    net->talk_wait[slot] = TALK_WAIT;
    net->talk_budget -= 1.0f;
    talk_clean(order.text, cmd->say, sizeof cmd->say);
    if (cmd->say_kind == TALK_NOTHING || (cmd->say_kind == TALK_SAY && !order.text[0])) return;
    if (cmd->say_kind == TALK_SIGN && !sign_place(game, slot ? &net->frame.guests[slot].body : game->player, &x, &y)) return;
    order.guest = talk_guest(game, slot);
    order.slot = (uint16)slot;
    order.x = (int16)x;
    order.y = (int16)y;
    order.kind = cmd->say_kind;
    if (!net->talk_held) talk_carry_out(game, &order);
    else if (net->order_count < TALK_ORDERS) net->orders[net->order_count++] = order;
}

/* A sign falls when the ground under it goes, or when somebody builds in its place. */
static void signs_update(GameState *game)
{
    uint32 i;
    for (i = 0; i < TALK_SIGNS; i++)
    {
        TalkSign *s = &game->talk.signs[i];
        if (s->text[0] && !sign_tile_free(game, s->x, s->y)) sign_remove(&game->talk, s);
    }
}

/* ---- the text field ----
   In a browser it is a real one above the canvas (web/shell.html): phones only
   show their keyboard for that. On the desktop it is drawn here. */
static void talk_send(GameState *game, uint32 kind, const char *typed)
{
    char text[SAY_MAX + 1u];
    int32 x, y;
    talk_clean(text, typed, SAY_MAX + 1u);
    if (kind == TALK_SAY && !text[0]) return;
    if (kind == TALK_SIGN && text[0] && !sign_place(game, game->player, &x, &y))
    {
        announce(game, "No room for a sign here");
        return;
    }
    if (kind == TALK_SIGN) sound_play(&game->sound, FX_PLACE);
    if (!network_active(game)) { if (kind == TALK_SIGN) sign_write(game, game->player, 1u, text); return; }
    game->net.pending_say = (uint8)kind;
    memcpy(game->net.pending_text, text, sizeof text);
}

/* The host says nothing about a text it does not take. Whoever wrote it learns
   that here, because it never comes back. */
static void talk_expect(GameState *game)
{
    TalkSent *sent = &game->sent[game->sent_count++ % TALK_SENT];
    sent->left = game->net.say[0] ? 4.0f : 0.0f;
    sent->after = game->talk.serial;
    sent->kind = game->net.say_kind;
    memcpy(sent->text, game->net.say, sizeof sent->text);
}

static int talk_came_back(const GameState *game, const TalkSent *sent)
{
    const Talk *t = &game->talk;
    uint32 i;
    for (i = 0; i < TALK_LINES && sent->kind == TALK_SAY; i++)
        if (t->lines[i].serial > sent->after && t->lines[i].slot == game->net.local && !strcmp(t->lines[i].text, sent->text)) return 1;
    for (i = 0; i < TALK_SIGNS && sent->kind == TALK_SIGN; i++)
        if (t->signs[i].serial > sent->after && !strcmp(t->signs[i].text, sent->text)) return 1;
    return 0;
}

static void talk_open(GameState *game, uint32 kind)
{
    const TalkSign *sign = sign_near(game, game->player);
    game->talk_open = (uint8)kind;
    game->talk_text[0] = 0;
    if (kind == TALK_SIGN && sign) memcpy(game->talk_text, sign->text, sizeof game->talk_text);
#if defined(__EMSCRIPTEN__)
    EM_ASM({
        var text = "";
        for (var i = $1; HEAPU8[i]; i++) text += String.fromCharCode(HEAPU8[i]);
        Module.openTalk($0, text);
    }, kind, game->talk_text);
#else
    while (GetCharPressed()) {}
#endif
}

static void talk_type(GameState *game)
{
#if !defined(__EMSCRIPTEN__)
    uint32 length = (uint32)strlen(game->talk_text);
    int key = game->talk_open == TALK_SIGN ? KEY_G : KEY_T, c;
    while ((c = GetCharPressed()) != 0)
    {
        if (c < 32 || c > 126 || length >= SAY_MAX) continue;
        if ((c == key || c == key + 32) && !game->talk_released) continue;      /* the key that opened this, held down */
        game->talk_text[length++] = (char)c;
        game->talk_text[length] = 0;
    }
    if (!IsKeyDown(key)) game->talk_released = 1;
    if (length && (IsKeyPressed(KEY_BACKSPACE) || IsKeyPressedRepeat(KEY_BACKSPACE))) game->talk_text[length - 1u] = 0;
    if (IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_KP_ENTER)) talk_send(game, game->talk_open, game->talk_text);
    else if (!IsKeyPressed(KEY_ESCAPE)) return;
    game->talk_open = game->talk_released = 0;
#else
    (void)game;
#endif
}

#if defined(__EMSCRIPTEN__)
static uint32 talk_sign_count(const Talk *t)
{
    uint32 i, count = 0;
    for (i = 0; i < TALK_SIGNS; i++) count += t->signs[i].text[0] != 0;
    return count;
}

/* The page says whether its field is open and hands over what was sent. */
static void talk_web_update(GameState *game, int button_shown, Rectangle button, int w, int h)
{
    char text[SAY_MAX + 1u] = {0};
    int kind = EM_ASM_INT({
        var sent = Module.talkSent;
        Module.talkSent = null;
        if (!sent) return 0;
        for (var i = 0; i < $1 && i < sent[1].length; i++) HEAPU8[$0 + i] = sent[1].charCodeAt(i);
        return sent[0];
    }, text, SAY_MAX);
    if (kind) talk_send(game, (uint32)kind, text);
    game->talk_open = (uint8)EM_ASM_INT({ return Module.talking || 0; });
    /* The page opens the field itself when this button is tapped: a phone shows its
       keyboard only from inside the touch event, and this frame comes later. */
    EM_ASM({
        Module.talkButton = $0 ? new Array($1, $2, $3, $4) : null;
        Module.talkOnline = $5;
    }, button_shown, button.x / w, button.y / h, button.width / w, button.height / h, network_active(game));
}
#endif

/* ---- looks ---- */
/* Once per frame: start the clock of every line that arrived since the last one. */
static void talk_update(GameState *game, const GameConfig *config, float dt)
{
    Talk *t = &game->talk;
    uint32 i;
    for (i = 0; i < TALK_LINES; i++)
    {
        const TalkLine *line = &t->lines[i];
        game->line_left[i] = fmaxf(0, game->line_left[i] - dt);
        if (line->serial <= game->heard) continue;
        game->line_left[i] = 4.5f + 0.06f * (float)strlen(line->text);
        game->line_who[i] = game->net.frame.guests[line->slot].id;
        if (config->show_chat && line->slot != game->net.local) sound_play(&game->sound, FX_PLACE);
    }
    game->heard = t->serial;
    for (i = 0; i < TALK_SENT; i++)
    {
        TalkSent *sent = &game->sent[i];
        if (sent->left <= 0) continue;
        if (talk_came_back(game, sent)) { sent->left = 0; continue; }
        sent->left -= dt;
        if (sent->left > 0) continue;
        announce(game, sent->kind == TALK_SIGN ? "Sign not put up" : "Message not shown");       /* refused, too many at once, or nobody there to judge */
        game->notice_time = 4;
        game->unshown++;
    }
}

static void signs_draw(const GameState *game, int32 x0, int32 y0, int32 x1, int32 y1)
{
    uint32 i;
    int row;
    for (i = 0; i < TALK_SIGNS; i++)
    {
        const TalkSign *s = &game->talk.signs[i];
        int x = s->x * (int)TILE_PIXELS, y = s->y * (int)TILE_PIXELS;
        if (!s->text[0] || s->x < x0 || s->x > x1 || s->y < y0 || s->y > y1) continue;
        DrawRectangle(x + 7, y + 8, 3, 8, color_make(84, 54, 38, 255));
        DrawRectangle(x, y, 16, 10, color_make(66, 42, 32, 255));
        DrawRectangle(x + 1, y + 1, 14, 8, color_make(190, 140, 84, 255));
        DrawRectangle(x + 1, y + 1, 14, 1, color_make(226, 180, 118, 255));
        for (row = 0; row < 2; row++)
            DrawRectangle(x + 3, y + 3 + row * 3, 6 + (int)(hash_tile(s->x, s->y, (uint32)row) % 5u), 1, color_make(84, 54, 38, 255));
    }
}

#define TALK_ROWS 5
typedef struct { char row[TALK_ROWS][SAY_MAX + 1u]; int count, width; } TalkRows;

/* Break at spaces, and inside a word that is wider than a row. */
static TalkRows talk_rows(const char *text, int size, int width)
{
    TalkRows r = {0};
    while (*text && r.count < TALK_ROWS)
    {
        char *row = r.row[r.count++];
        int n = 0, space = 0;
        while (text[n])
        {
            row[n] = text[n];
            row[n + 1] = 0;
            if (n && MeasureText(row, size) > width) break;
            if (text[n] == ' ') space = n;
            n++;
        }
        if (text[n] && space) n = space;
        row[n] = 0;
        text += n;
        while (*text == ' ') text++;
        if (MeasureText(row, size) > r.width) r.width = MeasureText(row, size);
    }
    return r;
}

/* A box whose tail points at tip. Moves up until it covers none of the boxes before it. */
static void bubble_draw(const char *text, Vector2 tip, int size, int w, Rectangle *taken, int *count, Color paper, Color ink, float alpha)
{
    TalkRows rows = talk_rows(text, size, (int)fminf((float)w - 40.0f, (float)size * 13.0f));
    float width = (float)rows.width + 16.0f, height = (float)(rows.count * (size + 3)) + 9.0f;
    Rectangle box = rectangle_make(roundf(mrui_clampf(tip.x - width * 0.5f, 4, fmaxf(4, (float)w - width - 4))), roundf(tip.y - height - 7), width, height);
    int i;
    for (i = 0; i < *count; i++)
        if (CheckCollisionRecs(box, taken[i])) { box.y = taken[i].y - height - 4; i = -1; }
    taken[(*count)++] = box;
    tip.x = mrui_clampf(tip.x, box.x + 9, box.x + width - 9);
    DrawRectangleRounded(rectangle_make(box.x - 2, box.y - 2, width + 4, height + 4), 0.35f, 5, ColorAlpha(ink, alpha));
    if (tip.y - box.y - height < 12)
        DrawTriangle(vector2_make(tip.x - 7, box.y + height), vector2_make(tip.x, box.y + height + 9), vector2_make(tip.x + 7, box.y + height), ColorAlpha(ink, alpha));
    DrawRectangleRounded(box, 0.35f, 5, ColorAlpha(paper, alpha));
    if (tip.y - box.y - height < 12)
        DrawTriangle(vector2_make(tip.x - 4, box.y + height - 1), vector2_make(tip.x, box.y + height + 5), vector2_make(tip.x + 4, box.y + height - 1), ColorAlpha(paper, alpha));
    for (i = 0; i < rows.count; i++)
        DrawText(rows.row[i], (int)(box.x + (width - (float)MeasureText(rows.row[i], size)) * 0.5f), (int)box.y + 6 + i * (size + 3), size, ColorAlpha(ink, alpha));
}

/* In screen pixels, so that it reads the same at any zoom. Whoever speaks out of
   sight goes into a short list at the left instead. */
static void talk_draw(const GameState *game, const GameConfig *config, Camera2D view, int w, int h, Vector2 list)
{
    const Talk *t = &game->talk;
    Rectangle taken[TALK_LINES + 1u];
    const TalkSign *sign = NULL;
    Vector2 own = player_center(game->player);
    float closest = 3.5f;
    int count = 0, far = 0, list_y = (int)list.y, size = w < 840 || h < 540 ? 12 : 16;
    uint32 n, i, back = t->said < TALK_LINES ? t->said : TALK_LINES;
    for (i = 0; i < TALK_SIGNS; i++)
    {
        const TalkSign *s = &t->signs[i];
        float d = Vector2Distance(own, vector2_make((float)s->x + 0.5f, (float)s->y + 0.5f));
        if (s->text[0] && d < closest) { closest = d; sign = s; }
    }
    if (sign)
    {
        /* Over the head of whoever stands in front of it to read. */
        float top = fabsf(own.x - (float)sign->x - 0.5f) < 1.2f ? fminf((float)sign->y, game->player->y - 0.4f) : (float)sign->y;
        bubble_draw(sign->text, GetWorldToScreen2D(vector2_make(((float)sign->x + 0.5f) * TILE_PIXELS, top * TILE_PIXELS - 1), view),
                    size, w, taken, &count, color_make(222, 176, 116, 255), color_make(58, 36, 28, 255), 1);
    }
    else
    {
        /* Carved stones and altars read like signs, in stone. */
        int32 x, y;
        if (stone_near(game, own, &x, &y))
        {
            uint32 relic = altar_relic(game, x, y);
            float top = fabsf(own.x - (float)x - 0.5f) < 1.2f ? fminf((float)y - 0.6f, game->player->y - 0.4f) : (float)y - 0.6f;
            const char *text = world_tile_get(game, x, y) == TK_TABLET ? carving_text(game, x, y) :
                               relic == RELIC_COUNT ? "60 gold. You have every relic." : TextFormat("%s: %s", RELICS[relic].name, RELICS[relic].effect);
            bubble_draw(text, GetWorldToScreen2D(vector2_make(((float)x + 0.5f) * TILE_PIXELS, top * TILE_PIXELS - 1), view),
                        size, w, taken, &count, color_make(196, 218, 232, 255), color_make(26, 36, 56, 255), 1);
        }
    }
    if (!network_active(game) || !config->show_chat) return;
    for (n = 1; n <= back; n++)                             /* the latest first */
    {
        const TalkLine *line;
        Vector2 at;
        uint32 later;
        int here;
        i = (t->said - n) % TALK_LINES;
        line = &t->lines[i];
        if (game->line_left[i] <= 0) continue;
        here = line->slot == game->net.local || (game->net.frame.guests[line->slot].id && game->net.frame.guests[line->slot].id == game->line_who[i]);
        at = line->slot == game->net.local ? vector2_make(game->player->x, game->player->y) : network_guest_at(game, config, line->slot);
        at = GetWorldToScreen2D(vector2_make((at.x + PLAYER_WIDTH * 0.5f) * TILE_PIXELS, at.y * TILE_PIXELS - (line->slot != game->net.local && config->player_tags ? 16.0f : 5.0f)), view);
        if (here && at.x > 0 && at.x < (float)w && at.y > 0 && at.y < (float)h)
        {
            /* Only what a miner said last hangs over it. */
            for (later = 1; later < n; later++) if (t->lines[(t->said - later) % TALK_LINES].slot == line->slot) break;
            if (later == n) bubble_draw(line->text, at, size, w, taken, &count, IVORY, INK, fminf(1, game->line_left[i] * 2));
        }
        else if (far++ < (game->touch_mode && w < 680 && h < 660 ? 1 : 3))
        {
            const char *label = TextFormat("P%u", line->slot + !!game->net.frame.guests[0].id);
            float alpha = fminf(1, game->line_left[i] * 2);
            int name = MeasureText(label, 12), x = (int)list.x, y = list_y, row;
            TalkRows rows = talk_rows(line->text, 12, (int)fminf(460, (float)(w - x - name - 28)));
            DrawRectangle(x, y, name + rows.width + 20, rows.count * 14 + 3, ColorAlpha(INK, alpha * 0.8f));
            DrawText(label, x + 5, y + 3, 12, ColorAlpha(MINT, alpha));
            for (row = 0; row < rows.count; row++) DrawText(rows.row[row], x + name + 13, y + 3 + row * 14, 12, ColorAlpha(IVORY, alpha));
            list_y += rows.count * 14 + 4;
        }
    }
}

#if !defined(__EMSCRIPTEN__)
static void talk_field_draw(const GameState *game, int w, int h, float time)
{
    int width = (int)fminf(620, (float)w - 24), x = (w - width) / 2, y = h * 7 / 10, size = 16;
    const char *text = game->talk_text;
    int sign = game->talk_open == TALK_SIGN;
    plaque(x, y, width, 58, BRASS);
    DrawText(sign ? "SIGN" : "SAY", x + 14, y + 11, size, BRASS);
    while (*text && MeasureText(text, size) > width - 90) text++;           /* keep the end in view */
    DrawText(text, x + 66, y + 11, size, IVORY);
    if (fmodf(time, 1.0f) < 0.6f) DrawRectangle(x + 68 + MeasureText(text, size), y + 10, 2, 18, MINT);
    DrawText(sign ? "ENTER   Put it down       empty   Take it away       ESC   Cancel" : "ENTER   Say it       ESC   Cancel", x + 14, y + 37, 12, SLATE);
}
#endif
