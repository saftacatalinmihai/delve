/* From the repo root, after building the pinned raylib:
   cc -std=c99 -O2 -Wall -Wextra -Werror -Ibuild/sdk/src tests/audio.c -Lbuild/sdk/src -Wl,-rpath,'$ORIGIN/sdk/src' -lraylib -lm -o build/audio-test
   ./build/audio-test             # offline, no audio device needed
   ./build/audio-test --device    # also exercise the real raylib stream
   ./build/audio-test --preview | ffplay -nodisp -autoexit -f f32le -ar 48000 -ch_layout stereo -
   # Headless Linux (Bash): ALSA_CONFIG_PATH=<(printf 'pcm.!default { type null }\n') ./build/audio-test --device

   # Optional checks: sanitizers; WASM/Node after make web.
   cc -std=c99 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -Wall -Wextra -Werror -Ibuild/sdk/src tests/audio.c -Lbuild/sdk/src -Wl,-rpath,'$ORIGIN/sdk/src' -lraylib -lm -o build/audio-asan && ./build/audio-asan
   EM_CONFIG="$PWD/vendor/emsdk/.emscripten" vendor/emsdk/upstream/emscripten/emcc -std=c99 -O2 -Wall -Wextra -Werror -DPLATFORM_WEB -Ibuild/sdk/src tests/audio.c build/web/libraylib.web.a -sUSE_GLFW=3 -sSTACK_SIZE=2097152 -o build/audio-test.js
   vendor/emsdk/node/24.19.0_64bit/bin/node build/audio-test.js
*/
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "../src/sound.h"

typedef struct {
    double energy, sum, side, edge;
    int samples;
    float peak;
} Meter;

static Soundscape sound;
static float pcm[2048];

static double measure(const char *label, int seconds, float music, float sfx, float depth, float danger)
{
    Meter m = {0};
    int i, frames, left = seconds*SOUND_RATE;
    double rms;
    while (left > 0)
    {
        frames = left < 1024 ? left : 1024;
        sound_render(&sound, pcm, frames, music, sfx, depth, danger);
        for (i = 0; i < frames*2; ++i)
        {
            float sample = pcm[i];
            assert(isfinite(sample) && fabsf(sample) < 1.0f);
            if (fabsf(sample) > m.peak) m.peak = fabsf(sample);
            m.energy += sample*sample;
            m.sum += sample;
            if (i%2) m.side += fabsf(sample - pcm[i-1]);
            if (i >= 2) m.edge += (sample-pcm[i-2])*(sample-pcm[i-2]);
        }
        m.samples += 2*frames;
        left -= frames;
    }
    rms = sqrt(m.energy/m.samples);
    printf("%-12s  peak %.4f  RMS %.4f  DC %+.6f\n", label, m.peak, rms, m.sum/m.samples);
    assert(fabs(m.sum/m.samples) < .003);
    if (music > 0)
    {
        assert(rms > .035 && rms < .25 && m.peak < .90f);
        assert(m.side/m.samples > .002);
        /* Even underground the plucks should cut through the low pads. */
        assert(sqrt(m.edge/m.energy) > .035);
    }
    else if (sfx > 0) assert(m.peak > .08f && m.peak < .85f);
    return rms;
}

static void check_effects(void)
{
    static const char *names[] = {
        "jump", "mine", "place", "ore", "slash", "bow", "magic", "hit", "kill",
        "hurt", "level", "forge", "heal", "dash", "portal", "death", "boss"
    };
    int fx, j;
    double rms[FX_COUNT];
    assert(sizeof names/sizeof names[0] == FX_COUNT);
    for (fx = 0; fx < FX_COUNT; ++fx)
    {
        memset(&sound, 0, sizeof sound);
        sound.online = 1;    /* submit the real events without opening a device */
        sound_render(&sound, pcm, 1024, 0, 1, 0, 0);
        sound_play(&sound, fx);
        j = sound.effects.count;
        sound_play(&sound, fx);
        assert(sound.effects.count == j);  /* same-frame collisions coalesce */
        rms[fx] = measure(names[fx], 2, 0, 1, 0, 0);
        assert(rms[fx] > .006 && rms[fx] < .20);
        for (j = 0; j < fx; ++j) assert(rms[j] != rms[fx]);
        assert(sound.effects.count == 0);
    }
    sound_play(&sound, -1);
    sound_play(&sound, FX_COUNT);
    assert(sound.effects.count == 0);
    sound_play(&sound, FX_DEATH);
    sound_render(&sound, pcm, 1024, 0, 0, 1, 1);  /* let the mute ramp finish */
    assert(measure("both muted", 1, 0, 0, 1, 1) == 0);
}

/* Run through the whole arrangement, changing the mix without a transport
   reset. A copy of the live state, rendered in smaller pieces, must produce
   exactly the same samples through the loop point. */
static void check_score(int preview)
{
    static Soundscape copy;
    float other[2048], last, peak = 0;
    int block, i;
    memset(&sound, 0, sizeof sound);
    sound.online = 1;
    for (block = 0; block < 160*50; ++block)
    {
        int second = block/50;
        float depth = second%80 >= 20 && second%80 < 70 ? 1 : 0;
        float danger = second%80 >= 40 && second%80 < 60 ? 1 : 0;
        if (second >= 80 && second < 80+FX_COUNT*4 && block%200 == 0)
            sound_play(&sound, (second-80)/4);
        sound_render(&sound, pcm, 960, .75f, .8f, depth, danger);
        for (i = 0; i < 1920; ++i)
        {
            assert(isfinite(pcm[i]) && fabsf(pcm[i]) < .96f);
            if (fabsf(pcm[i]) > peak) peak = fabsf(pcm[i]);
        }
        if (preview && fwrite(pcm, sizeof *pcm, 1920, stdout) != 1920) return;
    }
    last = pcm[1918];
    assert(!sound.tick && !sound.until_tick);
    copy = sound;
    sound_render(&sound, pcm, 1024, .75f, .8f, 0, 0);
    sound_render(&copy, other, 317, .75f, .8f, 0, 0);
    sound_render(&copy, other+634, 707, .75f, .8f, 0, 0);
    assert(!memcmp(pcm, other, sizeof pcm));
    assert(fabsf(last-pcm[0]) < .025f);
    if (!preview) printf("160s loop     peak %.4f  seam delta %.6f\n", peak, fabsf(last-pcm[0]));
    /* A sudden change of scene must not put a step in the reverb return. */
    while (sound.until_tick)
        sound_render(&sound, pcm, sound.until_tick < 1024 ? sound.until_tick : 1024, .75f, .8f, 0, 0);
    copy = sound;
    sound_render(&sound, pcm, 1, .75f, .8f, 1, 1);
    sound_render(&copy, other, 1, .75f, .8f, 0, 0);
    assert(fabsf(pcm[0]-other[0]) + fabsf(pcm[1]-other[1]) < .00001f);
}

static void check_burst(void)
{
    int fx, i, block;
    float peak = 0;
    memset(&sound, 0, sizeof sound);
    sound.online = 1;
    for (block = 0; block < 100; ++block)
    {
        for (fx = 0; fx < FX_COUNT; ++fx)
        {
            int before = sound.effects.count;
            sound_play(&sound, fx);
            if (!block) assert(sound.effects.count > before);
        }
        sound_render(&sound, pcm, 1024, 1, 1, 1, 1);
        for (i = 0; i < 2048; ++i)
        {
            assert(isfinite(pcm[i]) && fabsf(pcm[i]) < .96f);
            if (fabsf(pcm[i]) > peak) peak = fabsf(pcm[i]);
        }
    }
    printf("burst         peak %.4f\n", peak);
}

int main(int argc, char **argv)
{
    double surface, cave, fight;
    if (argc > 1 && !strcmp(argv[1], "--preview"))
    {
        check_score(1);
        return ferror(stdout) != 0;
    }
    sound_play(&sound, FX_JUMP);
    sound_update(&sound, 1, 1, 0, 0);
    assert(sound.effects.count == 0);
    sound_stop(&sound);
    surface = measure("surface", 12, 1, 0, 0, 0);
    memset(&sound, 0, sizeof sound);
    cave = measure("cave", 12, 1, 0, 1, 0);
    memset(&sound, 0, sizeof sound);
    fight = measure("combat", 12, 1, 0, 1, 1);
    assert(fabs(cave-surface) > .001 && fight > cave*1.1);
    check_effects();
    check_burst();
    check_score(0);
    if (argc > 1 && !strcmp(argv[1], "--device"))
    {
        memset(&sound, 0, sizeof sound);
        sound_start(&sound);
        assert(IsAudioDeviceReady());
        sound_play(&sound, FX_ORE);
        sound_update(&sound, .5f, .5f, 0, 0);
        assert(sound.started && !sound.queued && IsAudioStreamPlaying(sound.stream));
        sound_stop(&sound);
        assert(!sound.online && !IsAudioDeviceReady());
    }
    puts("audio OK");
    return 0;
}
