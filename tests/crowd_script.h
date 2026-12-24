/* Scripted miners for tests/bench_wire.c and tests/crowd.c. Included after game.c.
   "human" mixes digging, fighting, running, jumping and thumbs on sticks. */
typedef struct { uint32 until, jump_until, episode; int run, use; float speed; Vector2 aim; } Script;

static uint32 script_rng = 20261224u;
static float chance(void) { return rng_float(&script_rng); }
static uint32 ticks_about(float seconds) { return 1u + (uint32)(-logf(1.0f - 0.999f * chance()) * seconds * 60.0f); }

static void script_step(Script *s, Command *c, const Player *p, const char *mood, uint32 tick)
{
    int human = !strcmp(mood, "human");
    c->sequence = tick;
    if (!strcmp(mood, "idle")) return;
    if (tick >= s->until)
    {
        float roll = chance();
        s->run = (int)(rng_next(&script_rng) % 2u) * 2 - 1;
        s->speed = 1;
        s->use = 0;
        if (!strcmp(mood, "mine") || (human && roll < 0.35f))
        {
            /* Dig a tile or a tunnel: mostly standing, aim fixed on the rock. */
            s->use = chance() < 0.5f ? NET_DIG_DOWN : 1;
            s->aim = vector2_make((float)s->run * 1.4f, floorf(chance() * 2.0f) - 0.4f);
            if (chance() < 0.6f) s->run = 0;
            s->until = tick + ticks_about(1.6f);
        }
        else if (!strcmp(mood, "fight") || (human && roll < 0.45f))
        {
            s->use = chance() < 0.5f ? NET_FIRE : NET_BOW;
            s->aim = vector2_make(cosf(chance() * 6.28f) * 6, sinf(chance() * 6.28f) * 3);
            s->until = tick + ticks_about(0.9f);
        }
        else
        {
            if (human && roll > 0.85f) s->run = 0;
            if (human && chance() < 0.3f) s->speed = 0.4f + 0.6f * chance();      /* a thumb on a stick */
            s->until = tick + ticks_about(human ? 0.9f : 1.2f);
        }
    }
    if (tick >= s->jump_until && !c->held && s->run && chance() < 1.0f / 70)
    {
        c->jump = tick;
        c->held = 1;
        s->jump_until = tick + 6u + ticks_about(0.12f);
    }
    if (tick >= s->jump_until) c->held = 0;
    if (human && chance() < 1.0f / 600) { c->action_tick = tick; c->actions = ACT_DASH; }
    c->left = s->run < 0;
    c->right = s->run > 0;
    c->speed = (uint8)(17 * wire_round(s->speed * 15));
    c->use = (uint8)s->use;
    c->aim = vector2_make(mrui_clampf(p->x + 0.4f + s->aim.x, 1, WORLD_WIDTH - 2), mrui_clampf(p->y + 0.9f + s->aim.y, 1, WORLD_HEIGHT - 2));
}
