#include "audiohawk/spatial.h"
#include "audiohawk/dsp.h"
#include "audiohawk/effects.h"
#include "audiohawk/pitch.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#include <process.h>
#define test_pid _getpid
#define test_mkdir(p) _mkdir(p)
#define test_rmdir _rmdir
#else
#include <sys/stat.h>
#include <unistd.h>
#define test_pid getpid
#define test_mkdir(p) mkdir(p, 0700)
#define test_rmdir rmdir
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
/* Never open a real user's effects.conf, even when run from the repository. */
static char config_dir[128];
const char *ah_config_dir(void) { return config_dir; }
static AhSpatialState a, b;

static float test_fr(unsigned *seed)
{
    *seed = *seed * 1664525u + 1013904223u;
    return (*seed >> 8) / 8388608.f - 1.f;
}

static double response(unsigned rate, float hz, int bass, int treble, int amount, int polarity)
{
    AhSpatialParams p;
    ah_spatial_configure(&p, rate, true, amount, bass, treble);
    memset(&a, 0, sizeof(a));
    double input = 0, output = 0;
    for (unsigned i = 0; i < rate; ++i) {
        float x = 0.1f * sinf(6.28318530718f * hz * i / rate);
        float l = x, r = polarity * x;
        ah_spatial_process(&a, &p, &l, &r);
        CHECK(isfinite(l) && isfinite(r));
        if (polarity == 1) CHECK(fabsf(l - r) < 1e-6f);
        if (i > rate / 2) { input += 2 * x * x; output += l*l + r*r; }
    }
    return sqrt(output / input);
}

/* Smart Boost's speaker part: hw_boost_want() within the speakers' spare volume. */
static float boost_hw(float boost, float pre, float room)
{
    return fmaxf(1.f, fminf(fminf(boost / pre, 2.f), room));
}

/* Level where the EQ adds nothing, relative to AudioHawk off. */
static float boost_level(float boost, float hw, float pre)
{
    return pre * ah_boost_digital(boost, hw, pre) * hw;
}

int main(void)
{
    AhEffectsState fx, loaded;
    snprintf(config_dir, sizeof(config_dir), "audiohawk-test-%ld", (long)test_pid());
    CHECK(test_mkdir(config_dir) == 0);
    char config_path[160];
    snprintf(config_path, sizeof(config_path), "%s/effects.conf", config_dir);
    ah_effects_defaults(&fx);
    CHECK(fx.surround_bass == 25 && fx.surround_treble == 25 && fx.surround_amount == 50);
    FILE *f = fopen(config_path, "w"); CHECK(f);
    fputs("surround_virtualizer=true\n", f); fclose(f);
    CHECK(ah_effects_load(&loaded) == 0 && loaded.surround_bass == 25);
    fx.surround_virtualizer = true;
    fx.surround_amount = 83; fx.surround_bass = -5; fx.surround_treble = 500;
    CHECK(ah_effects_save(&fx) == 0);
    CHECK(ah_effects_load(&loaded) == 0);
    CHECK(loaded.surround_virtualizer && loaded.surround_amount == 85);
    CHECK(loaded.surround_bass == 0 && loaded.surround_treble == 100);
    fx.pitch = 40;
    CHECK(ah_effects_save(&fx) == 0);
    CHECK(ah_effects_load(&loaded) == 0);
    CHECK(loaded.pitch == 15);
    CHECK(remove(config_path) == 0);
    CHECK(test_rmdir(config_dir) == 0);

    unsigned rates[] = {44100, 48000, 96000, 192000, 384000};
    for (unsigned n = 0; n < sizeof(rates)/sizeof(rates[0]); ++n) {
        unsigned rate = rates[n];
        double bass = response(rate, 25, 25, 0, 0, 1);
        double treble = response(rate, rate * 0.4f, 0, 25, 0, 1);
        CHECK(fabs(bass - 1.25) < 0.005);
        CHECK(fabs(treble - 1.25) < 0.005);
        CHECK(response(rate, 40, 0, 0, 100, -1) > 0.98);
        CHECK(fabs(response(rate, 1000, 0, 0, 0, 1) - 1) < 1e-6);
        AhSpatialParams p;
        ah_spatial_configure(&p, rate, true, 100, 25, 25);
        CHECK(abs(p.room_delay - (int)(rate * 0.012)) <= 1);
        memset(&a, 0, sizeof(a)); memset(&b, 0, sizeof(b));
        double opposite = 0;
        for (unsigned i = 0; i < rate; ++i) {
            float l = i == rate/2 ? 0.5f : 0, r = 0;
            float rl = r, rr = l;
            ah_spatial_process(&a, &p, &l, &r);
            ah_spatial_process(&b, &p, &rl, &rr);
            CHECK(fabsf(l - rr) < 1e-6f && fabsf(r - rl) < 1e-6f);
            opposite += r*r;
        }
        CHECK(opposite > 0.00001);
        p.enabled = false;
        for (unsigned i = 0; i < rate; ++i) {
            float l = 0.1f, r = -0.05f;
            ah_spatial_process(&a, &p, &l, &r);
            if (i == rate-1) CHECK(l == 0.1f && r == -0.05f);
        }
        printf("%u Hz: bass %.4fx, treble %.4fx; symmetry, bass retention, bypass OK\n", rate, bass, treble);
    }
    static AhLimiter lim;
    ah_limiter_init(&lim, 48000, 0.f, 1.5f, 60.f, false);
    for (int i = 0; i < 10000; ++i) {
        float x = 0.6f * sinf(i * 0.05f), l = x, r = -0.5f * x;
        ah_limiter_tick(&lim, &l, &r);
        if (i >= lim.look) /* below the -1 dB knee: bit-exact, just delayed */
            CHECK(l == 0.6f * sinf((i - lim.look) * 0.05f) && r == -0.5f * l);
    }
    for (int i = 0; i < 10000; ++i) {
        float l = i * 0.01f, r = -l * 0.5f;
        ah_limiter_tick(&lim, &l, &r);
        CHECK(fabsf(l) <= 1.f && fabsf(r) <= 1.f);
        if (i >= lim.look && (i - lim.look) * 0.01f <= lim.ceil * AH_LIM_KNEE)
            CHECK(fabsf(r + l * 0.5f) < 1e-6f);
    }
    /* Maximum controls and a rate change must remain bounded after limiting. */
    AhSpatialParams p;
    ah_spatial_configure(&p, 48000, true, 100, 100, 100);
    float worst_step = 0.f, last = 0.f, raw_step = 0.f, raw_last = 0.f;
    for (int i = 0; i < 96000; ++i) {
        if (i == 48000) ah_spatial_configure(&p, 96000, true, 100, 100, 100);
        float l = 4.f * sinf(i * 0.013f), r = 3.f * cosf(i * 0.057f);
        ah_spatial_process(&a, &p, &l, &r);
        float raw = l;
        ah_limiter_tick(&lim, &l, &r);
        CHECK(isfinite(l) && isfinite(r) && fabsf(l) <= 1.f && fabsf(r) <= 1.f);
        if (i > 1000 && i < 48000) {
            if (fabsf(l - last) > worst_step) worst_step = fabsf(l - last);
            if (fabsf(raw - raw_last) > raw_step) raw_step = fabsf(raw - raw_last);
        }
        last = l;
        raw_last = raw;
    }
    /* Smooth gain, no clipping corners: steps stay within the input's own slope. */
    CHECK(worst_step <= raw_step + 1e-5f);

    /* -6 dBFS 1 kHz sine passes bit-exact; soft clip preserves kick punch on 2x boost. */
    {
        AhLimiter m;
        ah_limiter_init(&m, 48000, 0.f, 1.5f, 60.f, false);
        const float amp = powf(10.f, -6.f / 20.f);
        for (int i = 0; i < 4800; ++i) {
            float x = amp * sinf(6.28318530718f * 1000.f * i / 48000.f);
            float l = x, r = -x;
            ah_limiter_tick(&m, &l, &r);
            if (i >= m.look) {
                float d = amp * sinf(6.28318530718f * 1000.f * (i - m.look) / 48000.f);
                CHECK(l == d && r == -d);
            }
        }
        ah_limiter_init(&m, 48000, 0.f, 1.5f, 60.f, false);
        unsigned seed = 7;
        double kick_sq = 0.0, all_sq = 0.0;
        int nk = 0, na = 0;
        for (int i = 0; i < 48000 * 6; ++i) {
            float t = (i % 24000) / 48000.f;
            float t2 = ((i + 12000) % 24000) / 48000.f;
            float kick = 0.55f * sinf(6.28318530718f * (55.f + 140.f * expf(-t * 35.f)) * t) * expf(-t * 10.f)
                       + 0.15f * test_fr(&seed) * expf(-t * 60.f);
            float snare = 0.30f * test_fr(&seed) * expf(-t2 * 20.f)
                        + 0.15f * sinf(6.28318530718f * 190.f * t2) * expf(-t2 * 15.f);
            float vox = 0.10f * sinf(6.28318530718f * 220.f * i / 48000.f
                                     + 2.f * sinf(6.28318530718f * 5.f * i / 48000.f));
            float l = 2.f * (kick + snare + vox + 0.12f * test_fr(&seed));
            float r = 2.f * (kick + snare + vox + 0.12f * test_fr(&seed));
            ah_limiter_tick(&m, &l, &r);
            CHECK(fabsf(l) <= 1.0001f && fabsf(r) <= 1.0001f);
            if (i >= 48000 * 2) {
                double mid = 0.5 * ((double)l + (double)r);
                all_sq += mid * mid;
                na++;
                if (i % 24000 < 1200) {
                    kick_sq += mid * mid;
                    nk++;
                }
            }
        }
        double punch_db = 10.0 * log10((kick_sq / nk) / (all_sq / na));
        printf("limiter punch (2x boost): %.3f dB\n", punch_db);
        CHECK(punch_db >= 6.0);
    }

    /* Smart Boost split, for any preamp cut and spare speaker volume: 200% is twice
     * 100%, 100% adds no digital boost, and going from one setting to another (DSP
     * first, then speakers in the safe order) never lands above where it ends. */
    {
        static const float boosts[] = {1.f, 1.5f, 2.f}, pres[] = {1.f, 0.84f, 0.5f, 0.25f};
        static const float rooms[] = {1.f, 1.3f, 4.f};
        for (int r = 0; r < 3; ++r) {
            for (int i = 0; i < 12; ++i) {
                for (int j = 0; j < 12; ++j) {
                    const float b0 = boosts[i % 3], p0 = pres[i / 3];
                    const float b1 = boosts[j % 3], p1 = pres[j / 3];
                    const float h0 = boost_hw(b0, p0, rooms[r]), h1 = boost_hw(b1, p1, rooms[r]);
                    const float end = boost_level(b1, h1, p1);
                    const float at100 = boost_level(1.f, boost_hw(1.f, p1, rooms[r]), p1);
                    CHECK(fabsf(end - b1 * at100) < 1e-5f);
                    CHECK(ah_boost_digital(b1, h1, p1) > 1.f - 1e-6f);
                    CHECK(b1 > 1.f || ah_boost_digital(b1, h1, p1) < 1.f + 1e-6f);
                    CHECK(boost_level(b1, h0, p1) < end * 1.00001f);
                    CHECK(p1 * ah_boost_digital(b1, fmaxf(h0, h1), p1) * fminf(h0, h1) < end * 1.00001f);
                }
            }
        }
    }

    /* Graphic EQ lands on the drawn curve despite band overlap. */
    {
        static const float fq[10] = {32, 64, 125, 250, 500, 1000, 2000, 4000, 8000, 16000};
        static const float shapes[3][10] = {
            {6, 6, 6, 6, 6, 6, 6, 6, 6, 6},
            {6, -6, 6, -6, 6, -6, 6, -6, 6, -6},
            {12, 9, 4, 0, -3, -3, 0, 4, 9, 12},
        };
        for (int s = 0; s < 3; ++s) {
            AhEqBand bands[10];
            AhBiquad bq[10];
            for (int i = 0; i < 10; ++i) {
                bands[i].freq_hz = fq[i];
                bands[i].q = 0.667f;
                bands[i].gain_db = shapes[s][i];
            }
            ah_geq_design(bands, 10, 48000, bq);
            double worst = 0.0;
            for (int i = 0; i < 10; ++i) {
                double db = 0.0;
                for (int m = 0; m < 10; ++m)
                    db += ah_bq_mag_db(&bq[m], fq[i], 48000);
                if (fabs(db - shapes[s][i]) > worst)
                    worst = fabs(db - shapes[s][i]);
            }
            printf("geq shape %d: worst band error %.2f dB\n", s, worst);
            CHECK(worst < (s == 1 ? 1.5 : 0.5));
        }
    }
    memset(&a, 0, sizeof(a));
    for (int i = 0; i < 96000; ++i) {
        float l = 0, r = 0;
        ah_spatial_process(&a, &p, &l, &r);
        CHECK(l == 0 && r == 0);
    }
    CHECK(ah_pitch_clamp(40) == 15 && ah_pitch_clamp(-40) == -15);
    {
        AhPitchState ps;
        float l = 0.3f, r = -0.1f;
        ah_pitch_reset(&ps);
        ah_pitch_process(&ps, 0, &l, &r);
        CHECK(l == 0.3f && r == -0.1f);
    }
    {
        const unsigned rate = 48000;
        const float hz = 440.f;
        int zc0 = 0, zc12 = 0;
        float prev0 = 0, prev12 = 0;
        AhPitchState p0, p12;
        ah_pitch_reset(&p0);
        ah_pitch_reset(&p12);
        unsigned skip = AH_PITCH_BUF * 2;
        for (unsigned i = 0; i < rate + skip; ++i) {
            float x = sinf(6.28318530718f * hz * i / rate);
            float a = x, b = x, c = x, d = x;
            ah_pitch_process(&p0, 0, &a, &b);
            ah_pitch_process(&p12, 12, &c, &d);
            CHECK(isfinite(c) && isfinite(d));
            if (i > skip) {
                if (prev0 < 0 && a >= 0)
                    zc0++;
                if (prev12 < 0 && c >= 0)
                    zc12++;
            }
            prev0 = a;
            prev12 = c;
        }
        CHECK(zc0 > 400 && zc0 < 480);
        CHECK(zc12 > zc0);
    }
    {
        /* No clicks: shifting, changing, and switching off stay near the sine's slope. */
        AhPitchState ps;
        ah_pitch_reset(&ps);
        float jump = 0.f, prev = 0.f;
        for (int i = 0; i < 192000; ++i) {
            const int st = i < 96000 ? 3 : (i < 144000 ? -5 : 0);
            float l = 0.5f * sinf(6.28318530718f * 440.f * i / 48000.f), r = l;
            ah_pitch_process(&ps, st, &l, &r);
            if (i > 0 && fabsf(l - prev) > jump)
                jump = fabsf(l - prev);
            prev = l;
        }
        printf("pitch: biggest sample step %.4f (clean sine 0.0288)\n", jump);
        CHECK(jump < 0.06f);
    }
    puts("All spatial DSP and settings checks passed.");
    return 0;
}
