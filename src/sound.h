#ifndef DELVE_SOUND_H
#define DELVE_SOUND_H

#include <math.h>
#include <string.h>
#include "raylib.h"

enum {
    FX_JUMP, FX_MINE, FX_PLACE, FX_ORE, FX_SLASH, FX_BOW, FX_MAGIC, FX_HIT,
    FX_KILL, FX_HURT, FX_LEVEL, FX_FORGE, FX_HEAL, FX_DASH, FX_PORTAL,
    FX_DEATH, FX_BOSS, FX_COUNT
};

/* 96 bpm, 16 ticks to a bar. Count samples, not video frames. */
enum {
    SOUND_RATE = 48000, SOUND_BLOCK = 2048, SOUND_TICK = SOUND_RATE*60/(96*4),
    SOUND_ECHO = 3*SOUND_TICK, SOUND_VOICES = 80   /* room for every cue at once */
};
enum { SN_PLUCK, SN_GLASS, SN_PAD, SN_BASS, SN_DRUM, SN_AIR };

typedef struct { float left, right; } SoundPair;

typedef struct {
    int kind, age, length;
    float attack, inverse_length, pitch, bend, level, pan;
    float phase, overtone, low, band;
} SoundVoice;

typedef struct {
    SoundVoice voices[SOUND_VOICES];
    int count;
    unsigned noise;
} SoundBus;

/* The raylib stream belongs to the host. All DSP state lives here, never in
   a module static or on the audio thread, so dlclose can't strand a callback. */
typedef struct {
    AudioStream stream;
    int online, started, tick, until_tick, cursor, minor;
    unsigned queued, variation;
    float music_gain, effects_gain, depth, danger;
    SoundBus score, effects;
    SoundPair echo[SOUND_ECHO], damp;
} Soundscape;

/* Times in milliseconds, pitch in Hz. A negative age queues a second attack
   without leaving any pointers into an instrument or score table. */
static void sound_voice(SoundBus *bus, int kind, int delay, int attack, int length,
                        float start, float end, float level, float pan)
{
    SoundVoice *v;
    if (level < .0001f || bus->count == SOUND_VOICES) return;
    v = &bus->voices[bus->count++];
    v->kind = kind;
    v->age = -delay*(SOUND_RATE/1000);
    v->length = length*(SOUND_RATE/1000);
    v->attack = 1.0f/(float)(attack*(SOUND_RATE/1000));
    v->inverse_length = 1.0f/(float)v->length;
    v->pitch = end/SOUND_RATE;
    v->bend = (start-end)/SOUND_RATE;
    v->level = level;
    v->pan = pan;
    v->phase = v->overtone = v->low = v->band = 0;
}

/* One turn, parabolic sine with a peak correction. No per-sample libm calls. */
static float sound_wave(float *phase, float step)
{
    float x;
    *phase += step;
    if (*phase >= 1) *phase -= 1;
    x = *phase*2 - 1;
    x = 4*x*(fabsf(x) - 1);
    return x*(.775f + .225f*fabsf(x));
}

static SoundPair sound_mix(SoundBus *bus)
{
    SoundPair result = {0};
    int i = 0;
    while (i < bus->count)
    {
        SoundVoice *v = &bus->voices[i];
        float tail, env, pitch, x, attack;
        if (v->age < 0)
        {
            ++v->age;
            ++i;
            continue;
        }
        attack = (float)v->age*v->attack;
        tail = (float)(v->length-v->age)*v->inverse_length;
        env = tail*tail;
        pitch = v->pitch + v->bend*env;
        if (v->kind == SN_AIR)
        {
            /* Swept bandpass noise: breath, pick scrape and drum skins. */
            float f = 6.2831853f*pitch;
            bus->noise = 1664525u*bus->noise + 1013904223u;
            x = (float)(bus->noise >> 8)*(2.0f/16777216.0f) - 1;
            v->low += f*v->band;
            v->band += f*(x - v->low - .72f*v->band);
            x = v->band;
        }
        else
        {
            if (v->kind == SN_DRUM) pitch = v->pitch + v->bend*env*env*env*env;
            x = sound_wave(&v->phase, pitch);
            switch (v->kind)
            {
                case SN_PLUCK:
                {
                    /* Stretch the second string slightly. Its third harmonic
                       and the ninth of the first give a short, bright attack. */
                    float y = sound_wave(&v->overtone, 2.004f*pitch);
                    float z = x*(3-4*x*x);
                    x += env*(.36f*y + .21f*z + env*(.13f*y*(3-4*y*y) + .085f*z*(3-4*z*z)));
                    env *= tail;
                    break;
                }
                case SN_GLASS:
                    x += .40f*env*sound_wave(&v->overtone, 2.713f*pitch);
                    break;
                case SN_PAD:
                    x = .64f*x + .45f*sound_wave(&v->overtone, 1.003f*pitch) + .07f*x*(3-4*x*x);
                    if (tail > .42f) env = 1;
                    else { tail /= .42f; env = tail*tail*(3-2*tail); }
                    break;
                case SN_BASS:
                    x += .32f*tail*sound_wave(&v->overtone, 2*pitch) + .12f*x*(3-4*x*x);
                    env *= 2-tail;
                    break;
                case SN_DRUM: env *= env; break;
            }
        }
        if (attack < 1) env *= attack;
        x *= env*v->level;
        result.left += x*(1-v->pan);
        result.right += x*(1+v->pan);
        if (++v->age == v->length) *v = bus->voices[--bus->count];
        else ++i;
    }
    return result;
}

/* D Dorian in sunlight, D minor underground. Decide once per bar to keep
   the lead and the sustained chord on the same side of B/Bb. */
static float sound_hz(int midi, int minor)
{
    if (midi%12 == 11 && minor) --midi;
    return 440.0f*exp2f((float)(midi-69)/12);
}

static void sound_score(Soundscape *s)
{
    /* Thread of Daylight. Bass, then the four strings of the dulcimer. */
    enum { DM, CE, G, FF, CC, EM, AS, DF, AC };
    static const int chord[][5] = {
        {38,50,53,57,64}, {40,48,55,60,62}, {43,50,55,59,64}, {41,48,53,57,64},
        {36,48,52,55,62}, {40,50,55,59,64}, {45,50,52,55,57},
        {41,50,53,57,60}, {36,48,52,57,64}
    };
    static const int changes[32] = {
        DM,CE,G,DF, FF,CE,G,AS,  DM,AC,FF,G, DM,CC,EM,AS,
        FF,CE,DM,AC, G,FF,EM,AS, G,CC,FF,EM, DM,AC,G,AS
    };
    /* Eighth notes; 0 leaves the previous note hanging. */
    static const int melody[32][8] = {
        {69, 0,74,72, 0,69, 0,65}, {67, 0, 0, 0,64, 0,62, 0},
        { 0, 0,67, 0,71,69, 0, 0}, {65, 0, 0,64,62, 0, 0, 0},
        {69, 0,76,74, 0,72, 0,69}, {67, 0, 0, 0, 0,64,67, 0},
        {71, 0, 0,69, 0,67, 0, 0}, {64, 0,62, 0, 0, 0, 0, 0},
        { 0,69,74,72, 0,69, 0,65}, {64, 0, 0, 0, 0,60,64, 0},
        {65, 0,69, 0, 0,72, 0, 0}, {74, 0, 0,71,69, 0,67, 0},
        {65, 0, 0, 0,62, 0,65, 0}, {67, 0,72, 0, 0, 0,69, 0},
        {71, 0,74, 0,76, 0, 0, 0}, { 0,74, 0, 0,69, 0, 0, 0},
        {77, 0, 0,76, 0,72, 0, 0}, { 0,67,72, 0,74, 0, 0,76},
        {74, 0, 0, 0, 0,69,72, 0}, {69, 0, 0, 0,64, 0, 0, 0},
        {67, 0,71,74, 0,79, 0, 0}, {77, 0, 0,76, 0,72, 0,69},
        {67, 0, 0, 0,71, 0,74, 0}, {76, 0, 0, 0, 0, 0, 0, 0},
        { 0, 0,67, 0, 0, 0, 0, 0}, { 0, 0,64, 0, 0,62, 0, 0},
        {60, 0, 0, 0, 0, 0, 0, 0}, { 0, 0, 0, 0, 0, 0,64,67},
        {69, 0,74,72, 0,69, 0,65}, {64, 0, 0, 0,60, 0,62, 0},
        {67, 0, 0,69, 0,67, 0,64}, {62, 0, 0, 0, 0, 0, 0, 0}
    };
    static const int picking[4][8] = {
        {1,0,3,4,0,2,3,0}, {1,3,0,2,4,0,0,3},
        {0,2,1,0,3,4,0,2}, {1,0,0,4,0,3,0,0}
    };
    static const float spread[4] = {-.35f, .52f, -.55f, .28f};
    int bar = s->tick/16%32, beat = s->tick%16, lap = s->tick/512;
    int i, note, string, space = (bar >= 24 && bar < 28) || bar == 31;
    const int *c = chord[changes[bar]];
    SoundBus *b = &s->score;
    float d = s->depth, heat = s->danger, hz, gain;
    if (beat == 0)
    {
        s->minor = d > .5f;
        for (i = 0; i < 4; ++i)
        {
            hz = sound_hz(c[i+1], s->minor);
            gain = (.027f + .004f*d)*(1-.08f*heat);
            sound_voice(b, SN_PAD, i*28, 520+i*94, 3330, hz, hz, gain, spread[i]);
        }
        hz = sound_hz(c[0], s->minor);
        sound_voice(b, SN_BASS, 0, 12, 2670, hz, hz, .075f+.010f*d+.012f*heat, 0);
    }
    if (beat%2 == 0)
    {
        int eighth = beat/2;
        int lag = (eighth%2)*17;
        note = melody[bar][eighth];
        if (note)
        {
            hz = sound_hz(note, s->minor);
            gain = (eighth%2 ? .085f : .101f)*(1-.06f*heat);
            sound_voice(b, SN_AIR, lag, 1, 37, 4230, 1410, gain*.39f, .18f);
            sound_voice(b, SN_PLUCK, lag, 3, 1720, hz, hz, gain*(1-.62f*d), .16f);
            sound_voice(b, SN_GLASS, lag+8, 7, 2170, hz*.5f, hz*.5f, gain*.85f*d, -.24f);
            if ((bar >= 16 && bar < 24 && !lag) || (lap && eighth == 0))
                sound_voice(b, SN_GLASS, lag+24, 16, 2000, hz*2, hz*2, gain*.21f, .46f);
        }
        string = picking[space ? 3 : (bar+lap+bar/8)%3][eighth];
        if (string && (!space || !note))
        {
            hz = sound_hz(c[string], s->minor);
            gain = (lag ? .047f : .061f)*(1-.56f*d);
            sound_voice(b, SN_PLUCK, lag+7, 5, 1210, hz, hz, gain, spread[string-1]);
            /* The upper strings answer the lower, glassy cave melody. */
            if (!note && (eighth+bar)%3)
                sound_voice(b, SN_GLASS, lag+37, 4, 1540, hz*4, hz*4, .029f*d, -spread[string-1]);
        }
        if (!space || heat > .1f)
        {
            gain = (.023f*(1-d) + .066f*heat)*(lag ? 1 : .45f);
            sound_voice(b, SN_AIR, lag, 3, lag ? 124 : 72, 5300, 3400, gain, .36f);
        }
    }
    /* The quiet frame drum becomes a syncopated low-string ostinato with
       answering toms, rim and pickups. All stay on the same transport. */
    if (beat == 0 || beat == 10 || (beat == 6 && bar%2) || (beat == 14 && bar%4 == 3))
    {
        gain = (beat == 0 ? 1 : .67f)*(.043f*(1-d)*(space ? 0 : 1) + .22f*heat);
        sound_voice(b, SN_DRUM, 0, 2, 410, 156, 52, gain, 0);
        sound_voice(b, SN_AIR, 0, 1, 84, 1500, 360, gain*.58f, -.14f);
    }
    if (beat == 4 || beat == 12 || (bar%4 == 3 && beat == 15))
    {
        gain = heat*(beat == 15 ? .54f : 1);
        sound_voice(b, SN_DRUM, 0, 2, 320, 233, 124, .106f*gain, -.24f);
        sound_voice(b, SN_AIR, 6, 2, 228, 3000, 1050, .127f*gain, -.22f);
    }
    if (beat == 2 || beat == 5 || beat == 8 || beat == 11 || beat == 14)
    {
        hz = sound_hz((beat == 5 || beat == 11) ? c[1] : c[0], s->minor);
        sound_voice(b, SN_PLUCK, 0, 3, 475, hz, hz, .154f*heat, -.07f);
    }
    s->tick = (s->tick+1)%(2*32*16);
}

static void sound_play(Soundscape *s, int fx)
{
    /* Each row is one layer. Keep the reward calls in the key of the score;
       vary the pitch and position of physical sounds, not the game RNG. */
    static const struct {
        int fx, kind, delay, attack, length;
        float start, end, level, pan;
    } cue[] = {
        /*                           ms             Hz        gain    pan */
        { FX_JUMP,   SN_AIR,     0,  4,  111, 1300, 2600, .135f, -.10f },
        { FX_JUMP,   SN_BASS,    2,  6,  156,  166,  429, .134f,  .02f },
        { FX_JUMP,   SN_PLUCK,  23,  9,  140,  373,  766, .039f,  .21f },

        /* Pick bite, iron ping, little chips falling back. */
        { FX_MINE,   SN_DRUM,    0,  1,  183,  346,   89, .200f,  .00f },
        { FX_MINE,   SN_AIR,     0,  1,   82, 3810,  570, .256f,  .04f },
        { FX_MINE,   SN_GLASS,   3,  1,  168, 1170, 1060, .061f, -.16f },
        { FX_MINE,   SN_AIR,    38,  1,   68, 2750,  680, .129f,  .26f },
        { FX_MINE,   SN_PLUCK,  73,  1,   68,  518,  305, .061f, -.33f },

        { FX_PLACE,  SN_PLUCK,   0,  1,   95,  420,  284, .132f,  .02f },
        { FX_PLACE,  SN_DRUM,   14,  2,  240,  209,  103, .218f,  .00f },
        { FX_PLACE,  SN_AIR,    17,  1,  106, 1700,  410, .166f, -.11f },

        { FX_ORE,    SN_GLASS,   0,  2,  328,  880,  880, .095f, -.21f },
        { FX_ORE,    SN_PLUCK,  59,  2,  540, 1175, 1175, .108f,  .16f },
        { FX_ORE,    SN_GLASS, 141,  5,  350, 1760, 1760, .033f, -.38f },

        { FX_SLASH,  SN_AIR,     0, 24,  163,  490, 5100, .265f, -.30f },
        { FX_SLASH,  SN_AIR,    33,  8,  158, 3100,  270, .231f,  .31f },
        { FX_SLASH,  SN_GLASS,  45,  2,  138, 1260,  667, .045f,  .19f },

        { FX_BOW,    SN_AIR,     0,  1,   51, 4700, 1400, .208f, -.16f },
        { FX_BOW,    SN_PLUCK,   0,  1,  305,  294,  108, .170f, -.10f },
        { FX_BOW,    SN_PLUCK,   3,  1,  184,  598,  256, .076f,  .13f },
        { FX_BOW,    SN_AIR,    13, 12,  221, 1000, 2900, .128f,  .27f },

        { FX_MAGIC,  SN_GLASS,   0,  3,  351,  392, 1175, .117f, -.20f },
        { FX_MAGIC,  SN_GLASS,  35,  5,  430,  587, 1760, .076f,  .28f },
        { FX_MAGIC,  SN_AIR,    22, 30,  378, 2400,  540, .147f,  .09f },
        { FX_MAGIC,  SN_PLUCK, 104,  3,  392, 1175,  587, .075f, -.14f },

        { FX_HIT,    SN_DRUM,    0,  1,  255,  261,   59, .311f,  .00f },
        { FX_HIT,    SN_AIR,     0,  1,  110, 2550,  280, .312f,  .09f },
        { FX_HIT,    SN_PLUCK,  11,  1,   99,  367,  103, .152f, -.19f },

        { FX_KILL,   SN_BASS,    0,  3,  370,  237,   41, .177f,  .00f },
        { FX_KILL,   SN_AIR,     0,  2,  365, 3200,  210, .212f, -.15f },
        { FX_KILL,   SN_PLUCK,  45,  1,  204,  518,  218, .104f,  .24f },
        { FX_KILL,   SN_PLUCK, 102,  1,  237,  316,   94, .091f, -.31f },

        { FX_HURT,   SN_AIR,     0,  2,  220, 2800,  290, .245f,  .00f },
        { FX_HURT,   SN_BASS,    0,  2,  322,  233,   63, .217f, -.06f },
        { FX_HURT,   SN_BASS,   21,  2,  326,  211,   59, .141f,  .08f },
        { FX_HURT,   SN_DRUM,   77,  1,  306,  190,   49, .212f,  .00f },

        /* A rising broken Dm9. The low answer arrives with the last note. */
        { FX_LEVEL,  SN_PLUCK,   0,  3,  576,  294,  294, .157f, -.19f },
        { FX_LEVEL,  SN_PLUCK,  82,  3,  555,  349,  349, .144f,  .09f },
        { FX_LEVEL,  SN_PLUCK, 164,  3,  569,  440,  440, .138f, -.11f },
        { FX_LEVEL,  SN_GLASS, 246,  3,  624,  659,  659, .111f,  .34f },
        { FX_LEVEL,  SN_GLASS, 374,  4,  941,  880,  880, .122f, -.18f },
        { FX_LEVEL,  SN_PAD,   374, 26,  862,  147,  147, .093f,  .04f },

        { FX_FORGE,  SN_DRUM,    0,  1,  382,  366,   91, .258f,  .00f },
        { FX_FORGE,  SN_AIR,     0,  1,  104, 4510, 2200, .236f, -.06f },
        { FX_FORGE,  SN_GLASS,   2,  1,  812,  758,  752, .120f,  .12f },
        { FX_FORGE,  SN_GLASS,   3,  1,  446, 1299, 1291, .073f, -.23f },
        { FX_FORGE,  SN_AIR,    52, 48,  599, 5100, 1710, .071f,  .21f },

        { FX_HEAL,   SN_PAD,     0, 31,  616,  318,  330, .108f, -.18f },
        { FX_HEAL,   SN_GLASS,  44,  5,  530,  494,  494, .104f,  .22f },
        { FX_HEAL,   SN_GLASS, 144,  9,  638,  659,  659, .091f, -.23f },
        { FX_HEAL,   SN_GLASS, 266, 20,  550,  988,  988, .047f,  .32f },

        { FX_DASH,   SN_AIR,     0, 11,  265, 1200,  230, .341f, -.28f },
        { FX_DASH,   SN_BASS,    0,  4,  220,  186,   43, .138f,  .00f },
        { FX_DASH,   SN_AIR,    19, 17,  205, 3410,  400, .187f,  .37f },

        { FX_PORTAL, SN_AIR,     0, 91, 1250,  730, 3900, .133f,  .12f },
        { FX_PORTAL, SN_PAD,     0, 66, 1600,   73,  147, .117f, -.14f },
        { FX_PORTAL, SN_PAD,    64, 87, 1480,  110,  220, .115f,  .25f },
        { FX_PORTAL, SN_GLASS,  88, 14, 1250,  440,  880, .080f, -.36f },
        { FX_PORTAL, SN_GLASS, 294, 11, 1288,  587, 1175, .069f,  .45f },

        { FX_DEATH,  SN_DRUM,    0,  3,  871,  157,   42, .215f,  .00f },
        { FX_DEATH,  SN_GLASS,   0,  3,  847,  440,  440, .129f,  .18f },
        { FX_DEATH,  SN_PLUCK, 190,  4,  810,  349,  349, .146f, -.18f },
        { FX_DEATH,  SN_PLUCK, 380,  6,  832,  330,  330, .136f,  .10f },
        { FX_DEATH,  SN_PAD,   621, 46, 1280,  147,  145, .131f, -.08f },
        { FX_DEATH,  SN_BASS,  621, 12, 1300,   73,   68, .132f,  .00f },

        { FX_BOSS,   SN_DRUM,    0,  1,  881,  237,   44, .327f,  .00f },
        { FX_BOSS,   SN_AIR,     0,  7, 1048, 1200,  305, .239f, -.11f },
        { FX_BOSS,   SN_PAD,    32, 99, 1481,   66,   55, .151f,  .00f },
        { FX_BOSS,   SN_BASS,   44, 95, 1460,  135,  110, .180f,  .26f },
        { FX_BOSS,   SN_BASS,  120, 71, 1330,  187,  156, .158f, -.31f },
        { FX_BOSS,   SN_DRUM,  345,  1,  928,  170,   44, .236f,  .00f }
    };
    unsigned i;
    float tune = 1, pan = 0;
    if (!s->online || fx < 0 || fx >= FX_COUNT) return;
    /* Multiple hits on one frame shouldn't stack identical transients. */
    if (s->queued & (1u << fx)) return;
    s->queued |= 1u << fx;
    if (fx != FX_ORE && (fx <= FX_HURT || fx == FX_DASH || fx == FX_FORGE))
    {
        s->variation = s->variation*1664525u + 1013904223u;
        tune = .953f + .094f*(float)(s->variation >> 24)/255;
        pan = .12f*(float)((s->variation >> 16)&255u)/255 - .06f;
    }
    for (i = 0; i < sizeof cue/sizeof cue[0]; ++i)
    {
        if (cue[i].fx != fx) continue;
        sound_voice(&s->effects, cue[i].kind, cue[i].delay, cue[i].attack, cue[i].length,
                    cue[i].start*tune, cue[i].end*tune, cue[i].level, cue[i].pan+pan);
    }
}

static float sound_limit(float x)
{
    float excess = fabsf(x)-.62f;
    if (excess <= 0) return x;
    return copysignf(.62f+.34f*excess/(.34f+excess), x);
}

static float sound_slew(float value, float target, float step)
{
    if (value < target-step) return value+step;
    if (value > target+step) return value-step;
    return target;
}

static void sound_render(Soundscape *s, float *out, int frames, float music_volume,
                         float sfx_volume, float depth, float danger)
{
    int i;
    s->queued = 0;
    if (!s->started)
    {
        s->depth = depth;
        s->danger = danger;
        s->started = 1;
    }
    for (i = 0; i < frames; ++i)
    {
        SoundPair music, fx, late, early;
        float wet;
        if (!s->until_tick)
        {
            s->danger += (danger > s->danger ? .55f : .16f)*(danger-s->danger);
            sound_score(s);
            s->until_tick = SOUND_TICK;
        }
        --s->until_tick;
        music = sound_mix(&s->score);
        fx = sound_mix(&s->effects);
        /* A short reflection and a filtered, dotted-eighth repeat. The return
           crosses the stereo field and grows longer as the player descends. */
        late = s->echo[s->cursor];
        early = s->echo[(s->cursor+SOUND_ECHO-4093)%SOUND_ECHO];
        s->damp.left += .23f*(late.right-s->damp.left);
        s->damp.right += .23f*(late.left-s->damp.right);
        s->depth = sound_slew(s->depth, depth, 1.0f/SOUND_RATE);
        wet = .16f + .21f*s->depth;
        s->echo[s->cursor].left = music.left + wet*s->damp.left;
        s->echo[s->cursor].right = music.right + wet*s->damp.right;
        s->cursor = (s->cursor+1)%SOUND_ECHO;
        music.left += wet*(s->damp.left + .46f*early.left);
        music.right += wet*(s->damp.right + .46f*early.right);
        s->music_gain = sound_slew(s->music_gain, music_volume, 100.0f/SOUND_RATE);
        s->effects_gain = sound_slew(s->effects_gain, sfx_volume, 100.0f/SOUND_RATE);
        *out++ = sound_limit(music.left*s->music_gain + fx.left*s->effects_gain);
        *out++ = sound_limit(music.right*s->music_gain + fx.right*s->effects_gain);
    }
}

/* In the statically linked, single-threaded browser build, Web Audio requests
   samples on the same event loop as the game. A slow draw can span several
   requests: synthesize each one, rather than running out of queued blocks.
   Desktop must never give the mixer a pointer into a reloadable module. */
#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
#define DELVE_WEB_AUDIO_PULL
static struct {
    Soundscape *sound;
    float music, effects, depth, danger;
} web_mix;

static void sound_web_fill(void *samples, unsigned int frames)
{
    sound_render(web_mix.sound, samples, (int)frames, web_mix.music, web_mix.effects,
                 web_mix.depth, web_mix.danger);
}
#endif

static void sound_start(Soundscape *s)
{
    if (s->online) return;
    InitAudioDevice();
    if (!IsAudioDeviceReady()) return;
    SetAudioStreamBufferSizeDefault(SOUND_BLOCK);
    s->stream = LoadAudioStream(SOUND_RATE, 32, 2);
    SetAudioStreamBufferSizeDefault(0);
    if (!IsAudioStreamValid(s->stream))
    {
        CloseAudioDevice();
        return;
    }
#ifdef DELVE_WEB_AUDIO_PULL
    web_mix.sound = s;
    SetAudioStreamCallback(s->stream, sound_web_fill);
#endif
    PlayAudioStream(s->stream);
    s->online = 1;
}

static void sound_update(Soundscape *s, float music_volume, float sfx_volume, float depth, float danger)
{
#ifdef DELVE_WEB_AUDIO_PULL
    if (!s->online) return;
    web_mix.music = music_volume;
    web_mix.effects = sfx_volume;
    web_mix.depth = depth;
    web_mix.danger = danger;
#else
    float pcm[2*SOUND_BLOCK];
    int i;
    if (!s->online) return;
    /* Both halves may need filling on startup or after a slow frame. */
    for (i = 0; i < 2 && IsAudioStreamProcessed(s->stream); ++i)
    {
        sound_render(s, pcm, SOUND_BLOCK, music_volume, sfx_volume, depth, danger);
        UpdateAudioStream(s->stream, pcm, SOUND_BLOCK);
    }
#endif
}

static void sound_stop(Soundscape *s)
{
    if (!s->online) return;
    UnloadAudioStream(s->stream);
    CloseAudioDevice();
#ifdef DELVE_WEB_AUDIO_PULL
    web_mix.sound = NULL;
#endif
    memset(s, 0, sizeof *s);
}

#endif
