/* Distant scenery for the surface.
   Draw in a 280-pixel-high panorama. Each plane scrolls in its own integer
   pixel coordinates; noise belongs to the plane, never to the viewport. */

typedef struct {
    Color zenith, horizon, stone;
} SkyPalette;

/* In floor order: Shallows, Rootdeep, Hollow, Glimmer, Undercroft, Ember, Abyss. */
static const SkyPalette SKY_PALETTES[] = {
    { {  8,  45, 114, 255 }, { 255, 215, 159, 255 }, {  52,  75, 135, 255 } },
    { {  3,  64,  71, 255 }, { 224, 251, 159, 255 }, {  28,  98, 109, 255 } },
    { { 35,  15,  84, 255 }, { 252, 157, 167, 255 }, {  87,  59, 126, 255 } },
    { { 12,  23,  98, 255 }, { 143, 251, 237, 255 }, {  43,  71, 150, 255 } },
    { { 30,  18,  61, 255 }, { 195, 159, 224, 255 }, {  60,  46, 100, 255 } },
    { { 69,  17,  57, 255 }, { 255, 138,  81, 255 }, { 106,  47,  87, 255 } },
    { {  5,   7,  33, 255 }, { 127, 125, 219, 255 }, {  39,  32,  88, 255 } },
};

static void sky_sun_draw(const GameState *game, int x, int y, Color light)
{
    Vector2 center = vector2_make(x + 0.5f, y + 0.5f);
    Color gleam = color_make(255, 251, 212, 255);
    int i;
    glow_draw(game, center, 112.0f, light);
    glow_draw(game, center, 49.0f, color_make(255, 231, 153, 255));

    DrawRectangle(x - 45, y + 3, 91, 1, ColorAlpha(gleam, 0.27f));
    DrawRectangle(x - 20, y + 4, 53, 1, ColorAlpha(gleam, 0.35f));
    for (i = -1; i <= 1; i += 2)
    {
        DrawRectangle(x - 1, y + i*24, 3, 1, gleam);
        DrawRectangle(x, y + i*24 - 3, 1, 7, gleam);
    }

    /* Cut the disk and its thin corona in horizontal pixel runs. */
    for (i = -23; i <= 23; i++)
    {
        int a = (int)sqrtf(23*23 + 23 - i*i);
        int b = (int)sqrtf(24*24 + 24 - i*i);
        DrawRectangle(x - b, y + i, b - a, 1, ColorAlpha(gleam, 0.38f));
        DrawRectangle(x + a + 1, y + i, b - a, 1, ColorAlpha(gleam, 0.38f));
        if (abs(i) <= 14)
        {
            int r = (int)sqrtf(14*14 + 14 - i*i);
            DrawRectangle(x - r, y + i, 2*r + 1, 1, ColorLerp(WHITE, gleam, (i + 14)/28.0f));
        }
    }
}

/* Linear, not smooth, interpolation leaves sharp shoulders on the ridges. */
static float sky_crag(float x, uint32 seed)
{
    int i = (int)floorf(x);
    float a = noise_lattice(i, 0, seed), b = noise_lattice(i + 1, 0, seed);
    return a + (b - a)*(x - i) - 0.5f;
}

/* Overlapping banks of cumulus. Paint each puff from its gilt edge down
   to a flattened blue underbelly, then tear wisps off the trailing side. */
static void sky_clouds_draw(int w, float dx, float lift, float time, Color sky, Color light)
{
    Color pearl = ColorLerp(light, WHITE, 0.62f);
    Color rose = ColorLerp(light, color_make(255, 202, 202, 255), 0.55f);
    Color shadow = ColorLerp(sky, rose, 0.49f);
    for (int i = 0; i < 2; i++)
    {
        int span = i ? 317 : 198;
        int wind = (int)floorf(time*(i ? 2.8f : 1.4f) - dx*(i ? 0.040f : 0.018f));
        int origin = w/2 - (i ? 190 : 68) + wind;
        for (int bank = (-origin - 100)/span - 1; bank*span + origin < w + 110; bank++)
        {
            int x = origin + bank*span;
            int y = (i ? 40 : 76) + (int)(lift*7 + sky_crag(bank, 51u + i)*15);
            uint32 rng = hash_tile(i, bank, 154u) | 1u;
            if (x < -110) continue;
            for (int j = -4; j <= 4; j++)
            {
                int height = (5 - abs(j))*(i + 2) + (int)rng_below(&rng, 7u);
                int cx = x + j*(i ? 16 : 12);
                int base = y + (int)rng_below(&rng, 5u);
                int radius = height + 5;
                for (int row = 0; row < height; row++)
                {
                    float t = (float)row/height;
                    int r = (int)(radius*sqrtf(t*(2 - t) + 0.12f));
                    int left = cx - r + (int)rng_below(&rng, 3u);
                    int right = cx + r + (int)rng_below(&rng, 3u);
                    int width = right - left;
                    Color c = row < 2 ? pearl : ColorLerp(rose, shadow, t);
                    if (row == height - 1 || row == height - 3) width += radius;
                    DrawRectangle(left, base - height + row, width, 1, ColorAlpha(c, i ? 0.81f : 0.65f));
                }
            }
            for (int j = 0; j < 11; j++)
            {
                int u = x - 94 + (int)rng_below(&rng, 168u);
                int v = y - 2 + (int)rng_below(&rng, 11u);
                DrawRectangle(u, v, 4 + (int)rng_below(&rng, 31u), 1, ColorAlpha(pearl, 0.52f));
            }
        }
    }
}

static void sky_birds_draw(int w, float dx, float time, Color color)
{
    for (int i = 0; i < 7; i++)
    {
        int x = (int)fmodf(w*0.49f + 32 + time*8 - dx*0.060f - i*7 + sky_crag(i, 7u)*6, w + 80);
        int y = 38 + i*2 + (int)(sinf(time*0.72f + i)*2 + sky_crag(i, 55u)*11);
        int wing = sinf(i*2.7f + time*5.0f) > -0.3f ? -1 : 1;
        if (x < 0) x += w + 80;
        x -= 40;
        int reach = 1 + (i%3 != 1);
        DrawRectangle(x, y, 1, 1, color);
        DrawRectangle(x - reach, y + wing, reach, 1, color);
        DrawRectangle(x + 1, y + wing, reach, 1, color);
    }
}

/* Remains of an aqueduct. The span is open to the moving clouds; only
   the two tapered shoulders of each pointed arch are drawn. */
static void sky_arch_draw(int x, int y, int r, int height, Color stone, Color rim)
{
    for (int j = -r; j <= r; j++)
    {
        int a = abs(j), drop = a + a*a/(2*r);
        int end = a >= r - 1 ? height : drop + 4;
        DrawRectangle(x + j, y - height + drop, 1, end - drop, stone);
        DrawRectangle(x + j, y - height + drop, 1, 1, rim);
    }
}

static void sky_ruins_draw(int x, int y, const SkyPalette *p, Color sky, float time, int broken)
{
    Color stone = ColorLerp(p->stone, sky, 0.30f);
    Color shale = ColorLerp(stone, p->zenith, 0.43f);
    Color rim = ColorLerp(stone, p->horizon, 0.57f);
    Color glass = ColorLerp(p->horizon, WHITE, 0.58f);
    int i;
    sky_arch_draw(x - 15, y, 5, 12, stone, rim);
    sky_arch_draw(x + 13, y, 5, 11, stone, rim);
    if (!broken) sky_arch_draw(x, y, 8, 21, stone, rim);
    else
    {
        DrawRectangle(x - 9, y - 11, 6, 3, stone);
        DrawRectangle(x + 5, y - 9, 5, 3, stone);
    }
    for (i = 0; i < 4; i++)
    {
        const int towers[] = { -20, -9, 8, 18 };
        const int height[] = { 15, 30, 21, 9 };
        int rise = broken ? 9 + (i*7)%12 : height[i];
        int cx = x + towers[i], top = y - rise;
        DrawRectangle(cx - 2, top, 5, rise, stone);
        DrawRectangle(cx - 2, top, 1, rise, shale);
        DrawRectangle(cx + 2, top, 1, rise, rim);
        DrawRectangle(cx - 3, top, 7, 2, shale);
        DrawRectangle(cx, top + 3, 1, 3, glass);
        if (!broken && i < 2)
        {
            int spire = 8 + 5*i;
            for (int j = -3; j <= 3; j++)
            {
                int size = spire - abs(j)*(2 + i);
                DrawRectangle(cx + j, top - size, 1, size, j > 0 ? stone : shale);
            }
            DrawRectangle(cx, top - spire - 2, 1, 2, glass);
        }
        else if (i == 2)
        {
            /* Broken crown and a tattered streamer. */
            DrawRectangle(cx - 2, top - 4, 2, 4, stone);
            DrawRectangle(cx + 1, top - 2, 2, 2, stone);
            DrawRectangle(cx - 2, top - 10, 1, 7, shale);
            for (int j = 0; j < 11; j++)
                DrawRectangle(cx - 1 + j, top - 10 + (int)roundf(sinf(time*3 - j*0.52f)),
                              1, 3 - j/4, ColorLerp(p->horizon, color_make(210, 77, 95, 255), 0.65f));
        }
    }

    /* Faceted hanging rock, greenery, and a fall that dissolves in the air. */
    for (i = -26; i <= 23; i++)
    {
        uint32 chips = hash_tile(i, 0, 27u);
        int depth = 18 - abs(i + 3)*2/3 + (int)(sky_crag(i/4.0f, 20u)*8) + (int)(chips%4u);
        int ivy = (int)((chips >> 8) % 5u);
        Color facet = sky_crag(i/4.0f, 93u) > 0 ? shale : stone;
        if (depth > 0) DrawRectangleGradientV(x + i, y, 1, depth, facet, ColorLerp(facet, sky, 0.58f));
        DrawRectangle(x + i, y - ivy, 1, ivy + 2, stone);
        DrawRectangle(x + i, y - ivy, 1, 1, rim);
        if (chips % 9u == 0) DrawRectangle(x + i, y + depth + 3, 1, 2, stone);
    }
    for (i = 0; i < 3; i++)
    {
        int u = x + 12 + i;
        Color water = ColorLerp(sky, WHITE, i == 0 ? 0.92f : 0.48f);
        DrawRectangleGradientV(u, y, 1, 36 - 6*i, water, ColorAlpha(water, 0));
        DrawRectangle(u, y + (int)fmodf(11*time + 8*i, 22), 1, 3, ColorAlpha(WHITE, 0.44f));
    }
    for (i = 0; i < 8; i++)
    {
        int u = x + (i % 2 ? -1 : 1)*(29 + (i*7)%17);
        int v = y + (int)(sky_crag(i, 27u)*28 + 2*sinf(i + time));
        int r = 1 + i%3;
        for (int j = -r; j < r; j++)
        {
            int depth = 1 + (r - abs(j))*2 + (int)(hash_tile(i, j, 9u)%3u);
            DrawRectangle(u + j, v, 1, depth, j > 0 ? stone : shale);
        }
        DrawRectangle(u - r, v - 1, 2*r, 1, rim);
    }
}

/* The skyline and each crag's projected facets share a summit. Fan the
   snow gullies out from it, breaking their edges with finer scree. */
static void sky_alps_draw(int w, int center, int y, const SkyPalette *p, Color mist)
{
    Color snow = ColorLerp(WHITE, p->horizon, 0.37f);
    Color shade = ColorLerp(p->stone, color_make(176, 202, 244, 255), 0.66f);
    Color light = ColorLerp(p->stone, color_make(255, 158, 166, 255), 0.67f);
    Color rock = ColorLerp(p->stone, mist, 0.15f);
    int i, row;
    for (i = -center/128 - 1; i <= (w - center)/128 + 1; i++)
    {
        int summit = center + 128*i + (int)(sky_crag(i, 37u)*34.0f) - 18;
        int height = (i == 0 ? 54 : 86) + (int)(sky_crag(i, 94u)*23.0f);
        float sun = mrui_clampf((w*0.59f - summit)/48, -1, 1);
        int crest[221];
        if (summit < -110 || summit > w + 110) continue;
        for (int j = -110; j <= 110; j++)
        {
            float x = (float)(j + 142*i);
            crest[j + 110] = (int)(abs(j)*0.82f + 18*sky_crag(x/24, 21u) +
                                   10*sky_crag(x/8, 63u) + 4*sky_crag(x/3, 10u) + 2*sky_crag(x, 6u));
        }
        for (row = -13; row < height; row++)
        {
            float spread = 38.0f/fmaxf(18, row + 12);
            int bend = (int)(sky_crag(row/7.0f, 27u)*4 + sky_crag(row/2.0f, 69u)*2);
            float haze = mrui_clampf((row + 48.0f - height)/48, 0, 1);
            Color tones[] = { BLANK, ColorLerp(rock, mist, haze), ColorLerp(light, mist, haze),
                              ColorLerp(shade, mist, haze), ColorLerp(snow, mist, haze),
                              ColorLerp(ColorLerp(rock, shade, 0.53f), mist, haze) };
            int reach = clamp_int32(2*(row + 16), 1, 110);
            int end = clamp_int32(w - summit, -110, reach), start = 0, last = 0;
            for (int j = clamp_int32(-summit, -reach, 110); j <= end; j++)
            {
                int tone = 0;
                if (j < end && row >= crest[j + 110])
                {
                    float u = (float)(j + bend)*spread + 3*sky_crag((j + row)*0.08f, 536u);
                    float chisel = sky_crag(u/7, 73u + (uint32)i) + 0.67f*sky_crag(u/2, 42u);
                    float face = u*sun*0.005f + chisel + sky_crag((j + row)*0.32f, 63u)*0.19f;
                    int ice = row < 24 + chisel*26 || (row < 42 && row - crest[j + 110] <= 2);
                    if (ice) tone = face > 0.0f ? 4 : 3;
                    else if (face > 0.23f) tone = 2;
                    else tone = face > -0.07f ? 5 : 1;
                }
                if (tone != last)
                {
                    if (last) DrawRectangle(summit + start, y - height + row, j - start, 1, tones[last]);
                    last = tone;
                    start = j;
                }
            }
        }
    }
}

/* A stepped fir silhouette with ragged, downward-swept boughs. Tops
   overlap the preceding ridge; the bases disappear into valley mist. */
static void sky_forest_draw(int w, int h, int offset, int y, Color needles, Color mist, int layer)
{
    int step = 3 + layer*3;
    int bottom = y + 22;
    for (int u = -(offset % step) - step; u < w + step; u += step)
    {
        int x = u + offset;
        uint32 tree = hash_tile(x, layer, 91u);
        int base = y + (int)(sky_crag(x/71.0f, 41u + layer)*30 + sky_crag(x/19.0f, 11u)*9);
        int tall = 4 + 6*layer + (int)(tree % (6 + layer*8));
        int trunk = u + (int)((tree >> 12) % step);
        DrawRectangle(u, base, step, bottom - base, needles);
        DrawRectangle(trunk, base - tall, 1, tall, needles);
        for (int i = 3; i < tall; )
        {
            int breadth = 1 + i/5;
            int thickness = 1 + (int)((tree >> 4) & 1u);
            int bough = 2 + i%4;
            int l = (breadth*bough + (int)(tree & 7u))/5;
            int r = (breadth*bough + (int)((tree >> 2) & 7u))/5;
            tree >>= 1;
            if (l + r > 0) DrawRectangle(trunk - l, base - tall + i, l + r + 1, thickness, needles);
            i += thickness;
        }
    }
    DrawRectangleGradientV(0, y - 7, w, bottom - y + 7, ColorAlpha(mist, 0), mist);
    /* Carry the fog to the next ridge even through gaps in its trees. */
    if (bottom < h) DrawRectangle(0, bottom, w, layer == 2 ? h - bottom : 32, mist);
}

static void sky_draw(const GameState *game, const GameConfig *config, Camera2D camera, int screen_width, int screen_height, float time)
{
    const SkyPalette *p = &SKY_PALETTES[(game->run->floor - 1u) % ARRAY_COUNT(SKY_PALETTES)];
    Color sky = color_from_rgb(config->sky_color);
    Color high = ColorLerp(p->zenith, sky, 0.22f);
    Color middle = ColorLerp(color_make(87, 206, 225, 255), sky, 0.64f);
    Color low = ColorLerp(p->horizon, sky, 0.09f);
    float dx = camera.target.x - WORLD_WIDTH*TILE_PIXELS*0.5f;
    float dy = 80.0f*TILE_PIXELS - camera.target.y;
    float lift = dy/(220.0f + fabsf(dy));
    float phase = sinf(time*0.020f);
    float pixel = fmaxf(1.0f, screen_height/280.0f);
    int w = (int)ceilf(screen_width/pixel), h = (int)ceilf(screen_height/pixel);
    float narrow = mrui_clampf((312.0f - w)/170.0f, 0, 1);
    int sun_x = (int)((0.59f + 0.15f*narrow)*w - dx*0.002f);
    int sun_y = 49 + (int)(5.0f*lift - 6.0f*phase);
    int i;
    if (screen_width <= 0 || screen_height <= 0 || camera.zoom <= 0) return;

    /* No sky can show through the cave backwall below the surface row.
       Check just the visible columns, including a tile for shake/rounding. */
    int first = clamp_int32((int)((camera.target.x - camera.offset.x/camera.zoom)/TILE_PIXELS) - 1, 0, WORLD_WIDTH - 1);
    int last = clamp_int32((int)((camera.target.x + (screen_width - camera.offset.x)/camera.zoom)/TILE_PIXELS) + 1, 0, WORLD_WIDTH - 1);
    int deepest = game->surface_y[first];
    for (i = first + 1; i <= last; i++)
        if (game->surface_y[i] > deepest) deepest = game->surface_y[i];
    float bottom = camera.offset.y + ((deepest + 2)*TILE_PIXELS - camera.target.y)*camera.zoom;
    if (bottom <= 0) return;

    middle = ColorLerp(middle, color_scale(p->stone, 1.65f), 0.4f);
    middle = ColorLerp(middle, low, 0.08f - 0.08f*phase);
    rlPushMatrix();
    rlScalef(pixel, pixel, 1.0f);
    DrawRectangleGradientV(0, 0, w, 52, high, middle);
    DrawRectangleGradientV(0, 52, w, 45, middle, low);
    if (h > 97) DrawRectangle(0, 97, w, 28 + (int)(13*lift), low);
    sky_sun_draw(game, sun_x, sun_y, p->horizon);
    for (i = 0; i < w/6; i++)
    {
        uint32 star = hash_uint32((uint32)i + 76u);
        int x = (int)(star % (uint32)w), y = (int)((star >> 16) % 46u);
        Color c = ColorAlpha(WHITE, (0.50f + 0.27f*sinf(i + time*1.6f))*(1.0f - y/55.0f));
        if (abs(x - sun_x) < 33) continue;
        DrawRectangle(x, y, 1, 1, c);
        if (i % 9 == 0)
        {
            DrawRectangle(x - 1, y, 3, 1, ColorAlpha(c, 0.24f));
            DrawRectangle(x, y - 2, 1, 5, ColorAlpha(c, 0.24f));
        }
    }
    sky_clouds_draw(w, dx, lift, time, middle, p->horizon);
    for (i = -1; i < w/324 + 2; i++)
    {
        int x = (int)(w*(0.34f - 0.10f*narrow) - dx*0.027f) + i*324;
        if (x > -52 && x < w + 52)
            sky_ruins_draw(x, (i%2 ? 68 : 58) + (int)(lift*9 + 1.8f*sinf(time*0.78f + i)), p, sky, time, i%2);
    }
    sky_birds_draw(w, dx, time, p->stone);
    {
        int base = 125 + (int)(13*lift);
        Color mist = ColorLerp(p->horizon, sky, 0.6f);
        Color distant = ColorLerp(p->stone, low, 0.60f);
        for (i = 0; i < w; i++)
        {
            int x = i + (int)(dx*0.020f);
            int y = 93 + (int)(lift*9 + 32*sky_crag(x/31.0f, 47u) + 10*sky_crag(x/8.0f, 98u) + 4*sky_crag(x/2.0f, 11u));
            DrawRectangleGradientV(i, y, 1, base - y, distant, mist);
        }
        DrawRectangle(0, base, w, 18, mist);
        sky_alps_draw(w, w/2 - (int)(dx*0.042f), base, p, mist);
        sky_forest_draw(w, h, 3200 + (int)(dx*0.085f), base - 4, ColorLerp(p->stone, sky, 0.50f), mist, 0);
        sky_forest_draw(w, h, 3200 + (int)(dx*0.145f), 143 + (int)(17*lift), p->stone, ColorLerp(mist, p->stone, 0.32f), 1);
        sky_forest_draw(w, h, 3200 + (int)(dx*0.214f), 168 + (int)(23*lift), color_scale(p->stone, 0.74f), color_make(9, 18, 30, 255), 2);
    }
    rlPopMatrix();
}
