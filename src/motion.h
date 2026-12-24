/* How buttons and rock move a miner, and nothing else.
   The game runs this for every player. The browser stream runs the same code
   to predict everyone from their button changes, so both must agree to the
   last bit: only + - * /, comparisons and floorf/ceilf/fabsf, all exact in
   IEEE single precision on x86-64 and WebAssembly. No sinf, no expf, and
   never compile it with -ffast-math or fused multiply-add. Included by game.c. */
#ifndef DELVE_MOTION_H
#define DELVE_MOTION_H

#define MOVE_HIT_X        1u
#define MOVE_HIT_FLOOR    2u
#define MOVE_HIT_CEILING  4u
#define MOTION_JUMPED     8u
#define MOTION_DASHING   16u

#define PLAYER_WIDTH  0.8f
#define PLAYER_HEIGHT 1.8f

typedef struct {
    float x, y;              /* top-left, tiles */
    float vx, vy;            /* tiles per second */
    float coyote_timer, jump_buffer_timer;
    float dash_time, dash_cooldown;
    float walk_phase;
    uint8 on_ground, facing_left, jumped, reserved;
} Motion;

typedef struct {
    float move_x;            /* signed fraction of running speed */
    uint8 jump_pressed, jump_held, dash, reserved;
} MotionInput;

typedef struct {
    float move_speed, jump_speed, gravity;
    int wings;               /* one extra jump in the air */
} MotionRules;

static int tiles_solid(const uint8 (*tiles)[WORLD_WIDTH], int32 x, int32 y)
{
    if (x < 0 || x >= WORLD_WIDTH || y >= WORLD_HEIGHT) return 1;
    return y >= 0 && TILE_INFO[tiles[y][x]].solid;
}

static int tiles_box_overlaps(const uint8 (*tiles)[WORLD_WIDTH], float x, float y, float width, float height)
{
    int32 x0 = (int32)floorf(x), x1 = (int32)floorf(x + width - 0.0001f);
    int32 y0 = (int32)floorf(y), y1 = (int32)floorf(y + height - 0.0001f);
    int32 tile_x, tile_y;
    for (tile_y = y0; tile_y <= y1; tile_y++)
        for (tile_x = x0; tile_x <= x1; tile_x++)
            if (tiles_solid(tiles, tile_x, tile_y)) return 1;
    return 0;
}

/* Moves a box through the tile grid, one axis at a time, in steps smaller than
   half a tile so nothing tunnels. On contact it snaps flush to the tile edge. */
static uint32 tiles_box_move(const uint8 (*tiles)[WORLD_WIDTH], float *x, float *y, float width, float height, float dx, float dy)
{
    uint32 hits = 0, steps, i;
    float largest = fmaxf(fabsf(dx), fabsf(dy));
    float step_x, step_y;
    steps = (uint32)ceilf(largest / 0.4f);
    if (steps < 1u) steps = 1u;
    step_x = dx / (float)steps;
    step_y = dy / (float)steps;
    for (i = 0; i < steps; i++)
    {
        if (step_x != 0.0f)
        {
            *x += step_x;
            if (tiles_box_overlaps(tiles, *x, *y, width, height))
            {
                if (step_x > 0.0f) *x = floorf(*x + width) - width - 0.001f;
                else *x = floorf(*x) + 1.0f;
                hits |= MOVE_HIT_X;
                step_x = 0.0f;
            }
        }
        if (step_y != 0.0f)
        {
            *y += step_y;
            if (tiles_box_overlaps(tiles, *x, *y, width, height))
            {
                if (step_y > 0.0f)
                {
                    *y = floorf(*y + height) - height - 0.001f;
                    hits |= MOVE_HIT_FLOOR;
                }
                else
                {
                    *y = floorf(*y) + 1.0f;
                    hits |= MOVE_HIT_CEILING;
                }
                step_y = 0.0f;
            }
        }
    }
    return hits;
}

/* Returns zero while the dash is still cooling down. */
static int motion_dash(Motion *m, float direction)
{
    if (m->dash_cooldown > 0) return 0;
    if (direction == 0) direction = m->facing_left ? -1.0f : 1.0f;
    m->vx = 28.0f * direction;
    m->dash_time = .13f;
    m->dash_cooldown = 1.15f;
    return 1;
}

/* One step. Returns what happened, for the caller's sounds, dust and damage.
   fall_speed receives the vertical speed carried into the collision. */
static uint32 motion_step(const uint8 (*tiles)[WORLD_WIDTH], Motion *m, const MotionRules *rules,
                          MotionInput input, float dt, float *fall_speed)
{
    uint32 events = 0, hits;
    float acceleration;

    m->coyote_timer = m->on_ground ? 0.1f : fmaxf(0.0f, m->coyote_timer - dt);
    m->jump_buffer_timer = input.jump_pressed ? 0.12f : fmaxf(0.0f, m->jump_buffer_timer - dt);
    if (m->on_ground) m->jumped = 0;
    if (m->jump_buffer_timer > 0.0f &&
        (m->coyote_timer > 0.0f || (rules->wings && !m->jumped && input.jump_pressed)))
    {
        if (m->coyote_timer <= 0.0f) m->jumped = 1;
        m->vy = -rules->jump_speed;
        m->jump_buffer_timer = 0.0f;
        m->coyote_timer = 0.0f;
        m->on_ground = 0;
        events |= MOTION_JUMPED;
    }

    acceleration = (m->on_ground ? 80.0f : 45.0f) * dt;
    m->vx = approachf(m->vx, input.move_x * rules->move_speed, acceleration);
    if (input.move_x != 0.0f) m->facing_left = (uint8)(input.move_x < 0.0f);

    m->vy += rules->gravity * dt;
    if (!input.jump_held && m->vy < 0.0f) m->vy += rules->gravity * 1.6f * dt;    /* short hop on release */
    if (m->vy > 48.0f) m->vy = 48.0f;

    m->dash_cooldown = fmaxf(0, m->dash_cooldown - dt);
    if (m->dash_time > 0)
    {
        m->dash_time -= dt;
        m->vy = 0;
        m->vx = signf(m->vx) * 28;
        events |= MOTION_DASHING;
        if (m->dash_time <= 0) m->vx = signf(m->vx) * rules->move_speed;
    }

    *fall_speed = m->vy;
    hits = tiles_box_move(tiles, &m->x, &m->y, PLAYER_WIDTH, PLAYER_HEIGHT, m->vx * dt, m->vy * dt);
    if (hits & MOVE_HIT_X)
    {
        /* Step up one-tile ledges while walking, like Terraria. */
        float direction = signf(m->vx);
        m->dash_time = 0;
        if (m->on_ground && input.move_x != 0.0f &&
            !tiles_box_overlaps(tiles, m->x + direction * 0.06f, m->y - 1.0f, PLAYER_WIDTH, PLAYER_HEIGHT))
        {
            m->y -= 1.0f;
            m->x += direction * 0.06f;
        }
        else m->vx = 0.0f;
    }
    m->on_ground = (uint8)((hits & MOVE_HIT_FLOOR) != 0u);
    if (hits & (MOVE_HIT_FLOOR | MOVE_HIT_CEILING)) m->vy = 0.0f;
    if (m->y < -20.0f) m->y = -20.0f;

    /* stride follows distance walked */
    if (m->on_ground) m->walk_phase += fabsf(m->vx) * dt * 2.4f;
    return events | hits;
}

#endif
