#include "audiohawk/advanced.h"
#include "audiohawk/dsp.h"
#include "audiohawk/effects.h"
#include "audiohawk/profiles.h"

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

static char config_dir[128];
const char *ah_config_dir(void) { return config_dir; }

static float peak_of(const float *l, const float *r, int n)
{
    float p = 0.f;
    for (int i = 0; i < n; ++i) {
        float a = fabsf(l[i]) > fabsf(r[i]) ? fabsf(l[i]) : fabsf(r[i]);
        if (a > p)
            p = a;
    }
    return p;
}

static void tone(float *l, float *r, int n, unsigned rate, float hz, float amp)
{
    for (int i = 0; i < n; ++i) {
        float x = amp * sinf(6.28318530718f * hz * (float)i / (float)rate);
        l[i] = x;
        r[i] = x;
    }
}

/* Music-like test signal: bass, mids, sibilance, stereo noise, clicks and a hiss floor. */
#define SW_RATE 48000
#define SW_N (SW_RATE * 3)
#define SW_SKIP (SW_RATE / 4)

static float sw_x[2][SW_N], sw_a[2][SW_N], sw_b[2][SW_N];

static float frand(unsigned *s)
{
    *s = *s * 1664525u + 1013904223u;
    return ((float)(*s >> 8) / (float)(1 << 24)) * 2.f - 1.f;
}

static float saw(double f, int i)
{
    const double p = fmod(f * (double)i / 48000.0, 1.0);
    return (float)(2.0 * p - 1.0);
}

static void make_signal(void)
{
    unsigned s = 1234;
    float pl = 0.f, pr = 0.f, pc = 0.f;
    for (int i = 0; i < SW_N; ++i) {
        const float t = (float)i / SW_RATE;
        /* Loud and quiet halves, then half a second of nothing but hiss. */
        const float lvl = i / (SW_RATE / 2) == 4 ? 0.f : (i / (SW_RATE / 2)) % 2 ? 0.25f : 1.0f;
        pc += 0.02f * (frand(&s) - pc);
        pl += 0.2f * (frand(&s) - pl);
        pr += 0.2f * (frand(&s) - pr);
        const float c = 0.20f * sinf(6.2831853f * 60.f * t) + 0.08f * sinf(6.2831853f * 1000.f * t) +
                        0.05f * sinf(6.2831853f * 3200.f * t) +
                        0.05f * sinf(6.2831853f * 6500.f * t) + 2.0f * pc;
        const float click = lvl > 0.f && (i % (SW_RATE / 4)) < 24 ? 0.5f : 0.f;
        sw_x[0][i] = lvl * (c + 0.12f * pl + 0.05f * frand(&s)) + click + 0.004f * frand(&s);
        sw_x[1][i] = lvl * (c + 0.12f * pr + 0.05f * frand(&s)) + click + 0.004f * frand(&s);
    }
}

static void sweep_run(const AhAdvancedState *s, float (*out)[SW_N])
{
    AhAdvancedEngine *e = ah_advanced_create();
    CHECK(e);
    ah_advanced_apply(e, s, SW_RATE);
    memcpy(out, sw_x, sizeof(sw_x));
    for (int i = 0; i < SW_N; i += 512)
        ah_advanced_process_block(e, out[0] + i, out[1] + i,
                                  (uint32_t)(i + 512 <= SW_N ? 512 : SW_N - i), SW_RATE);
    ah_advanced_destroy(e);
    for (int i = 0; i < SW_N; ++i) {
        CHECK(out[0][i] == out[0][i] && out[1][i] == out[1][i]);
        CHECK(fabsf(out[0][i]) < 16.f && fabsf(out[1][i]) < 16.f);
    }
}

/* Difference between two runs, in dB relative to the input. */
static double sweep_diff(float (*a)[SW_N], float (*b)[SW_N])
{
    double d = 0.0, x = 0.0;
    for (int ch = 0; ch < 2; ++ch) {
        for (int i = SW_SKIP; i < SW_N; ++i) {
            d += (double)(a[ch][i] - b[ch][i]) * (double)(a[ch][i] - b[ch][i]);
            x += (double)sw_x[ch][i] * (double)sw_x[ch][i];
        }
    }
    return 10.0 * log10(d / x + 1e-12);
}

/* Every control of every effect has to change the sound when it goes from its
 * minimum to its maximum. This is the guard against sliders that do nothing.
 * Some controls only matter once a neighbour is off its neutral default (the
 * frequency of an EQ band with 0 dB gain), so those get a second and third
 * try with the other controls at their maximum, then minimum. */
static void check_every_control(bool verbose)
{
    make_signal();
    for (int slot = 0; slot < AH_ADV_SLOTS; ++slot) {
        /* Centre Balance only acts on a lopsided centre, so feed it one: the same
         * sound in both ears, 3 dB quieter on the right. */
        make_signal();
        if (slot == AH_ADV_CENTRE_BALANCE)
            for (int i = 0; i < SW_N; ++i)
                sw_x[1][i] = 0.7f * sw_x[0][i];
        const int count = ah_advanced_param_count(slot);
        CHECK(count >= 1 && count <= AH_ADV_PARAMS);
        CHECK(ah_advanced_param(slot, count) == NULL);
        for (int i = 0; i < count; ++i) {
            const AhAdvParam *p = ah_advanced_param(slot, i);
            CHECK(p && p->key && p->label && p->unit);
            CHECK(p->min < p->max && p->step > 0.f);
            CHECK(p->def >= p->min && p->def <= p->max);
            for (int j = 0; j < i; ++j)
                CHECK(strcmp(p->key, ah_advanced_param(slot, j)->key) != 0);

            double best = -200.0;
            for (int others = 0; others < 3 && best < -60.0; ++others) {
                AhAdvancedState s;
                ah_advanced_defaults(&s);
                s.on[slot] = true;
                /* The anchor only acts on what the Space effects added. */
                s.on[AH_ADV_ROOM] |= slot == AH_ADV_CENTRE_ANCHOR;
                for (int j = 0; j < count && others > 0; ++j) {
                    const AhAdvParam *q = ah_advanced_param(slot, j);
                    s.param[slot][j] = others == 1 ? q->max : q->min;
                }
                s.param[slot][i] = p->min;
                sweep_run(&s, sw_a);
                s.param[slot][i] = p->max;
                sweep_run(&s, sw_b);
                const double d = sweep_diff(sw_a, sw_b);
                if (d > best)
                    best = d;
            }
            if (verbose)
                printf("%-36s %-20s %7.1f dB\n", ah_advanced_slot_title(slot), p->label, best);
            if (best < -60.0) {
                fprintf(stderr, "FAIL: %s / %s does nothing (%.1f dB)\n",
                        ah_advanced_slot_title(slot), p->label, best);
                exit(1);
            }
        }
    }
}

int main(int argc, char **argv)
{
    snprintf(config_dir, sizeof(config_dir), "audiohawk-adv-%ld", (long)test_pid());
    CHECK(test_mkdir(config_dir) == 0);
    char path[160];
    snprintf(path, sizeof(path), "%s/advanced.conf", config_dir);

    AhAdvancedState s, loaded;
    ah_advanced_defaults(&s);
    CHECK(s.param[AH_ADV_DC][0] == 10.f);
    CHECK(!ah_advanced_any_active(&s));
    s.on[AH_ADV_COMPRESSOR] = true;
    s.param[AH_ADV_COMPRESSOR][0] = -23.5f; /* threshold */
    s.param[AH_ADV_COMPRESSOR][1] = 99.f;   /* ratio, over the limit */
    CHECK(ah_advanced_any_active(&s));
    CHECK(ah_advanced_save(&s) == 0);
    CHECK(ah_advanced_load(&loaded) == 0);
    CHECK(loaded.on[AH_ADV_COMPRESSOR]);
    CHECK(loaded.param[AH_ADV_COMPRESSOR][0] == -23.5f);
    CHECK(loaded.param[AH_ADV_COMPRESSOR][1] == 20.f);

    /* A 0.3.5b file: on/off survives, the old amounts fall back to defaults, and
     * a mono checker that was on but not folding stays that way. */
    FILE *old = fopen(path, "w");
    CHECK(old);
    fputs("on.mono_check=true\namt.mono_check=50\non.hall=true\namt.hall=85\n", old);
    fclose(old);
    CHECK(ah_advanced_load(&loaded) == 0);
    CHECK(loaded.on[AH_ADV_MONO] && loaded.param[AH_ADV_MONO][0] == 0.f);
    CHECK(loaded.on[AH_ADV_HALL] && loaded.param[AH_ADV_HALL][1] == 1.8f);

    ah_advanced_apply_preset(&s, 1);
    CHECK(!ah_advanced_any_active(&s));
    ah_advanced_apply_preset(&s, 2);
    CHECK(s.on[AH_ADV_DYN_BASS] && s.on[AH_ADV_LIMITER]);
    CHECK(s.param[AH_ADV_COMPRESSOR][1] == 2.f);

    AhAdvancedEngine *eng = ah_advanced_create();
    CHECK(eng);

    const unsigned rate = 48000;
    const int n = 4800;
    float *l = calloc((size_t)n, sizeof(float));
    float *r = calloc((size_t)n, sizeof(float));
    CHECK(l && r);

    /* DC removal knocks a standing offset down. */
    ah_advanced_defaults(&s);
    s.on[AH_ADV_DC] = true;
    s.param[AH_ADV_DC][0] = 30.f;
    for (int i = 0; i < n; ++i) {
        l[i] = 0.25f;
        r[i] = 0.25f;
    }
    ah_advanced_apply(eng, &s, rate);
    ah_advanced_process_block(eng, l, r, (uint32_t)n, rate);
    float dc = 0.f;
    for (int i = n / 2; i < n; ++i)
        dc += l[i] + r[i];
    dc /= (float)n;
    CHECK(fabsf(dc) < 0.05f);

    /* Limiter holds a hot tone under its ceiling, even with input gain on top. */
    ah_advanced_reset(eng);
    ah_advanced_defaults(&s);
    s.on[AH_ADV_LIMITER] = true;
    s.param[AH_ADV_LIMITER][0] = 6.f;  /* input gain */
    s.param[AH_ADV_LIMITER][1] = -3.f; /* ceiling, 0.708 */
    tone(l, r, n, rate, 400.f, 1.4f);
    ah_advanced_apply(eng, &s, rate);
    ah_advanced_process_block(eng, l, r, (uint32_t)n, rate);
    CHECK(peak_of(l, r, n) < 0.72f);
    CHECK(peak_of(l + n / 2, r + n / 2, n / 2) > 0.5f);

    /* A/B bypass leaves the dry signal. */
    ah_advanced_reset(eng);
    ah_advanced_defaults(&s);
    s.on[AH_ADV_DISTORT] = true;
    s.param[AH_ADV_DISTORT][0] = 36.f;
    s.ab_bypass = true;
    tone(l, r, n, rate, 800.f, 0.4f);
    float dry0 = l[100];
    ah_advanced_apply(eng, &s, rate);
    ah_advanced_process_block(eng, l, r, (uint32_t)n, rate);
    CHECK(fabsf(l[100] - dry0) < 1e-6f);

    /* Stereo width makes L and R differ on a sided signal. */
    ah_advanced_reset(eng);
    ah_advanced_defaults(&s);
    s.on[AH_ADV_STEREO_IMAGE] = true;
    s.param[AH_ADV_STEREO_IMAGE][0] = 200.f;
    for (int i = 0; i < n; ++i) {
        float x = 0.3f * sinf(6.28318530718f * 700.f * (float)i / (float)rate);
        l[i] = x;
        r[i] = -x;
    }
    ah_advanced_apply(eng, &s, rate);
    ah_advanced_process_block(eng, l, r, (uint32_t)n, rate);
    CHECK(fabsf(l[200] - r[200]) > 0.2f);

    /* Stereo Image at its defaults (120%, mono below 100 Hz) highpasses only the
     * side. A 30 Hz side tone comes out more than 15 dB down, a 130 Hz one gains
     * no more than the width, and a 30 Hz mid tone passes untouched. */
    for (int k = 0; k < 3; ++k) {
        const float hz = k == 1 ? 130.f : 30.f;
        ah_advanced_reset(eng);
        ah_advanced_defaults(&s);
        s.on[AH_ADV_STEREO_IMAGE] = true;
        tone(l, r, n, rate, hz, 0.3f);
        if (k < 2) /* side only */
            for (int i = 0; i < n; ++i)
                r[i] = -r[i];
        ah_advanced_apply(eng, &s, rate);
        ah_advanced_process_block(eng, l, r, (uint32_t)n, rate);
        float side = 0.f;
        for (int i = n / 2; i < n; ++i)
            side = fmaxf(side, 0.5f * fabsf(l[i] - r[i]));
        if (k == 0)
            CHECK(side < 0.3f * 0.178f);
        else if (k == 1)
            CHECK(side <= 0.3f * 1.2f);
        else
            for (int i = 0; i < n; ++i) {
                const float in = 0.3f * sinf(6.28318530718f * hz * (float)i / (float)rate);
                CHECK(l[i] == r[i] && fabsf(l[i] - in) < 1e-6f);
            }
    }

    /* Soft-knee compressor pulls a hot tone down. */
    ah_advanced_reset(eng);
    ah_advanced_defaults(&s);
    s.on[AH_ADV_COMPRESSOR] = true;
    s.param[AH_ADV_COMPRESSOR][0] = -30.f; /* threshold */
    s.param[AH_ADV_COMPRESSOR][1] = 8.f;   /* ratio */
    s.param[AH_ADV_COMPRESSOR][5] = 0.f;   /* makeup */
    tone(l, r, n, rate, 440.f, 0.85f);
    ah_advanced_apply(eng, &s, rate);
    ah_advanced_process_block(eng, l, r, (uint32_t)n, rate);
    CHECK(peak_of(l + n / 2, r + n / 2, n / 2) < 0.40f);

    /* Bauer crossfeed keeps a sided signal finite and less isolated. */
    ah_advanced_reset(eng);
    ah_advanced_defaults(&s);
    s.on[AH_ADV_CROSSFEED] = true;
    for (int i = 0; i < n; ++i) {
        float x = 0.4f * sinf(6.28318530718f * 400.f * (float)i / (float)rate);
        l[i] = x;
        r[i] = 0.f;
    }
    ah_advanced_apply(eng, &s, rate);
    ah_advanced_process_block(eng, l, r, (uint32_t)n, rate);
    CHECK(l[300] == l[300] && r[300] == r[300]);
    CHECK(fabsf(l[300]) < 2.f && fabsf(r[300]) < 2.f);
    CHECK(peak_of(r + n / 2, r + n / 2, n / 2) > 0.02f);

    /* K-weighted loudness does not explode a quiet tone. */
    ah_advanced_reset(eng);
    ah_advanced_defaults(&s);
    s.on[AH_ADV_LOUDNESS] = true;
    tone(l, r, n, rate, 1000.f, 0.05f);
    ah_advanced_apply(eng, &s, rate);
    ah_advanced_process_block(eng, l, r, (uint32_t)n, rate);
    CHECK(peak_of(l, r, n) < 0.5f);
    CHECK(l[100] == l[100] && r[100] == r[100]);

    AhAdvancedMeters m;
    ah_advanced_meters(eng, &m);
    CHECK(m.peak >= 0.f);

    /* Room reverb: each channel walks its own delay line, so the first echo lands at 29 ms. */
    ah_advanced_reset(eng);
    ah_advanced_defaults(&s);
    s.on[AH_ADV_ROOM] = true;
    memset(l, 0, sizeof(float) * (size_t)n);
    memset(r, 0, sizeof(float) * (size_t)n);
    l[0] = 1.f;
    ah_advanced_apply(eng, &s, rate);
    ah_advanced_process_block(eng, l, r, (uint32_t)n, rate);
    int first = -1;
    for (int i = 1; i < n && first < 0; ++i)
        if (fabsf(l[i]) > 1e-6f)
            first = i;
    CHECK(first == (29 * (int)rate) / 1000);

    /* De-esser turns a loud 7 kHz tone down and leaves a 300 Hz one alone. */
    for (int pass = 0; pass < 2; ++pass) {
        ah_advanced_reset(eng);
        ah_advanced_defaults(&s);
        s.on[AH_ADV_DEESSER] = true;
        s.param[AH_ADV_DEESSER][2] = 12.f; /* max reduction */
        tone(l, r, n, rate, pass ? 300.f : 7000.f, 0.5f);
        ah_advanced_apply(eng, &s, rate);
        ah_advanced_process_block(eng, l, r, (uint32_t)n, rate);
        const float pk = peak_of(l + n / 2, r + n / 2, n / 2);
        CHECK(pass ? pk > 0.48f : pk < 0.30f);
    }

    /* Spectral gate: a tone under the threshold drops by the range, one over it passes. */
    for (int pass = 0; pass < 2; ++pass) {
        ah_advanced_reset(eng);
        ah_advanced_defaults(&s);
        s.on[AH_ADV_SPEC_GATE] = true;
        s.param[AH_ADV_SPEC_GATE][0] = -40.f; /* threshold */
        tone(l, r, n, rate, 1000.f, pass ? 0.3f : 0.002f);
        ah_advanced_apply(eng, &s, rate);
        ah_advanced_process_block(eng, l, r, (uint32_t)n, rate);
        const float pk = peak_of(l + n / 2, r + n / 2, n / 2);
        CHECK(pass ? pk > 0.28f : pk < 0.0005f);
    }

    /* Saturation keeps the wave's polarity: the negative half stays negative. */
    ah_advanced_reset(eng);
    ah_advanced_defaults(&s);
    s.on[AH_ADV_DISTORT] = true;
    tone(l, r, n, rate, 200.f, 0.5f);
    ah_advanced_apply(eng, &s, rate);
    ah_advanced_process_block(eng, l, r, (uint32_t)n, rate);
    float lowest = 0.f, highest = 0.f;
    for (int i = n / 2; i < n; ++i) {
        lowest = fminf(lowest, l[i]);
        highest = fmaxf(highest, l[i]);
    }
    CHECK(highest > 0.2f && fabsf(lowest + highest) < 0.02f);

    /* Mono checker at 0 % and widening at 100 % are true bypasses. */
    ah_advanced_reset(eng);
    ah_advanced_defaults(&s);
    s.on[AH_ADV_MONO] = true;
    s.param[AH_ADV_MONO][0] = 0.f;
    s.on[AH_ADV_WIDEN] = true;
    s.param[AH_ADV_WIDEN][0] = 100.f;
    tone(l, r, n, rate, 440.f, 0.3f);
    for (int i = 0; i < n; ++i)
        r[i] *= -0.5f;
    dry0 = r[777];
    ah_advanced_apply(eng, &s, rate);
    ah_advanced_process_block(eng, l, r, (uint32_t)n, rate);
    CHECK(fabsf(r[777] - dry0) < 1e-6f);

    /* Identical L/R reads full mono compatibility. */
    ah_advanced_reset(eng);
    ah_advanced_defaults(&s);
    s.on[AH_ADV_DC] = true;
    tone(l, r, n, rate, 440.f, 0.3f);
    ah_advanced_apply(eng, &s, rate);
    ah_advanced_process_block(eng, l, r, (uint32_t)n, rate);
    ah_advanced_meters(eng, &m);
    CHECK(m.corr > 0.98f);

    /* An effect switched back on must not replay what it held when it was
     * switched off. */
    for (int slot = 0; slot < AH_ADV_SLOTS; ++slot) {
        AhAdvancedState on, off;
        ah_advanced_defaults(&on);
        on.on[slot] = true;
        /* No random noise, so two engines can be compared. */
        on.param[AH_ADV_TAPE][2] = -96.f;
        on.param[AH_ADV_VINYL][0] = on.param[AH_ADV_VINYL][1] = 0.f;
        off = on;
        off.on[slot] = false;
        AhAdvancedEngine *se = ah_advanced_create();
        CHECK(se);
        ah_advanced_apply(se, &on, 48000);
        tone(l, r, n, 48000, 440.f, 0.8f);
        ah_advanced_process_block(se, l, r, (uint32_t)n, 48000);
        ah_advanced_apply(se, &off, 48000);
        memset(l, 0, sizeof(float) * (size_t)n);
        memset(r, 0, sizeof(float) * (size_t)n);
        ah_advanced_process_block(se, l, r, (uint32_t)n, 48000);
        ah_advanced_apply(se, &on, 48000);
        memset(l, 0, sizeof(float) * (size_t)n);
        memset(r, 0, sizeof(float) * (size_t)n);
        ah_advanced_process_block(se, l, r, (uint32_t)n, 48000);
        /* It has to sound like an engine that never ran the effect. */
        AhAdvancedEngine *fresh = ah_advanced_create();
        CHECK(fresh);
        float *fl = calloc((size_t)n, sizeof(float));
        float *fr = calloc((size_t)n, sizeof(float));
        CHECK(fl && fr);
        /* Same switch from off, so both get the same fade-in. */
        ah_advanced_apply(fresh, &off, 48000);
        ah_advanced_process_block(fresh, fl, fr, (uint32_t)n, 48000);
        ah_advanced_apply(fresh, &on, 48000);
        ah_advanced_process_block(fresh, fl, fr, (uint32_t)n, 48000);
        float diff = 0.f;
        for (int i = 0; i < n; ++i)
            diff = fmaxf(diff, fmaxf(fabsf(l[i] - fl[i]), fabsf(r[i] - fr[i])));
        free(fl);
        free(fr);
        ah_advanced_destroy(fresh);
        if (diff > 1e-6f) {
            fprintf(stderr, "%s replays old audio\n", ah_advanced_slot_key(slot));
            CHECK(false);
        }
        ah_advanced_destroy(se);
    }

    /* Gain match ramps from unity when switched back on, not from its old gain. */
    {
        AhAdvancedState gs;
        ah_advanced_defaults(&gs);
        gs.on[AH_ADV_HEADROOM] = true;
        gs.param[AH_ADV_HEADROOM][0] = -12.f;
        gs.gain_match = true;
        AhAdvancedEngine *ge = ah_advanced_create();
        CHECK(ge);
        ah_advanced_apply(ge, &gs, 48000);
        for (int k = 0; k < 20; ++k) {
            tone(l, r, n, 48000, 440.f, 0.3f);
            ah_advanced_process_block(ge, l, r, (uint32_t)n, 48000);
        }
        gs.gain_match = false;
        ah_advanced_apply(ge, &gs, 48000);
        tone(l, r, n, 48000, 440.f, 0.3f);
        ah_advanced_process_block(ge, l, r, (uint32_t)n, 48000);
        gs.gain_match = true;
        ah_advanced_apply(ge, &gs, 48000);
        for (int i = 0; i < n; ++i)
            l[i] = r[i] = 0.3f;
        ah_advanced_process_block(ge, l, r, (uint32_t)n, 48000);
        CHECK(l[600] < 0.3f * 0.2512f * 1.4f); /* past the fade; fixed: 1.0x, stale gain: 2.0x */
        ah_advanced_destroy(ge);
    }

    /* Changing settings while audio plays must not click: a 50 Hz tone moves
     * 0.003 per sample, and the switch lands on its crest. */
    {
        static const struct {
            int from, to, param;
            float value;
        } k[] = {
            { AH_ADV_LIMITER, -1, 0, 6.f },   /* limiter off */
            { AH_ADV_HIGHPASS, -1, 0, 80.f }, /* high-pass off */
            { -1, AH_ADV_TAPE, 2, -96.f },    /* tape on */
            { -1, AH_ADV_SPEC_GATE, 0, -40.f },
            { AH_ADV_COMPRESSOR, AH_ADV_COMPRESSOR, 5, 24.f }, /* makeup jump */
        };
        for (size_t c = 0; c < sizeof(k) / sizeof(k[0]); ++c) {
            AhAdvancedState cs;
            ah_advanced_defaults(&cs);
            if (k[c].from >= 0)
                cs.on[k[c].from] = true;
            if (k[c].to < 0)
                cs.param[k[c].from][k[c].param] = k[c].value;
            AhAdvancedEngine *ce = ah_advanced_create();
            CHECK(ce);
            ah_advanced_apply(ce, &cs, 48000);
            float last = 0.f, worst = 0.f;
            for (int b = 0, pos = 0; b < 12; ++b) {
                const int len = b == 0 ? 240 : n; /* a quarter cycle: crest */
                if (b == 6) {
                    if (k[c].from >= 0 && k[c].from != k[c].to)
                        cs.on[k[c].from] = false;
                    if (k[c].to >= 0) {
                        cs.on[k[c].to] = true;
                        cs.param[k[c].to][k[c].param] = k[c].value;
                    }
                    ah_advanced_apply(ce, &cs, 48000);
                }
                for (int i = 0; i < len; ++i, ++pos)
                    l[i] = r[i] = 0.5f * sinf(6.28318530718f * 50.f * (float)pos / 48000.f);
                ah_advanced_process_block(ce, l, r, (uint32_t)len, 48000);
                for (int i = 0; i < len; ++i) {
                    if (b == 6)
                        worst = fmaxf(worst, fabsf(l[i] - last));
                    last = l[i];
                }
            }
            if (worst > 0.08f) {
                fprintf(stderr, "switch %zu steps %.3f\n", c, worst);
                CHECK(false);
            }
            ah_advanced_destroy(ce);
        }
    }

    /* Leaving A/B must not play what the delay lines held when it was entered. */
    {
        AhAdvancedState as;
        ah_advanced_defaults(&as);
        as.on[AH_ADV_ROOM] = true;
        as.on[AH_ADV_LIMITER] = true;
        AhAdvancedEngine *ae = ah_advanced_create();
        CHECK(ae);
        ah_advanced_apply(ae, &as, 48000);
        tone(l, r, n, 48000, 440.f, 0.8f);
        ah_advanced_process_block(ae, l, r, (uint32_t)n, 48000);
        for (int k = 0; k < 2; ++k) {
            as.ab_bypass = k == 0;
            ah_advanced_apply(ae, &as, 48000);
            memset(l, 0, sizeof(float) * (size_t)n);
            memset(r, 0, sizeof(float) * (size_t)n);
            ah_advanced_process_block(ae, l, r, (uint32_t)n, 48000);
        }
        CHECK(peak_of(l, r, n) < 1e-6f);
        ah_advanced_destroy(ae);
    }

    ah_advanced_destroy(eng);
    free(l);
    free(r);

    /* Profile definitions check */
    const AhProfileDef *defs = ah_profile_defs();
    for (int p = 0; p < AH_PROFILE_COUNT; ++p) {
        const AhProfileDef *prof = &defs[p];
        CHECK(prof->id == (AhProfileId)p);

        /* Copy its fx, run ah_effects_clamp, assert unchanged (memcmp) */
        AhEffectsState fx_copy = prof->fx;
        ah_effects_clamp(&fx_copy);
        CHECK(memcmp(&fx_copy, &prof->fx, sizeof(AhEffectsState)) == 0);

        /* Start from ah_advanced_defaults, ah_advanced_apply_set with its adv, copy, ah_advanced_clamp, assert unchanged */
        AhAdvancedState adv_st;
        ah_advanced_defaults(&adv_st);
        ah_advanced_apply_set(&adv_st, prof->adv);
        AhAdvancedState adv_copy = adv_st;
        ah_advanced_clamp(&adv_copy);
        CHECK(memcmp(&adv_copy, &adv_st, sizeof(AhAdvancedState)) == 0);

        /* Assert every adv entry has slot < AH_ADV_SLOTS and param < ah_advanced_param_count(slot) */
        if (prof->adv) {
            for (const AhAdvSet *set = prof->adv; set->slot >= 0; ++set) {
                CHECK(set->slot < AH_ADV_SLOTS);
                if (set->param >= 0) {
                    CHECK(set->param < ah_advanced_param_count(set->slot));
                }
            }
        }
    }

    /* Assert apply_set keeps a pre-set app_name/n_apps */
    AhAdvancedState app_test;
    ah_advanced_defaults(&app_test);
    snprintf(app_test.app_name, sizeof(app_test.app_name), "test-app");
    app_test.n_apps = 5;
    ah_advanced_apply_set(&app_test, defs[0].adv);
    CHECK(strcmp(app_test.app_name, "test-app") == 0);
    CHECK(app_test.n_apps == 5);

    /* Centre effects must leave the sides alone, and a full anchor must hand the
     * centre back exactly as it was before the Space effects. */
    {
        static float a[2][SW_N], d[2][SW_N];
        make_signal();
        AhAdvancedState cs;
        ah_advanced_defaults(&cs);
        cs.on[AH_ADV_CENTRE_FOCUS] = true;
        cs.param[AH_ADV_CENTRE_FOCUS][1] = 0.f; /* side level 0 dB */
        sweep_run(&cs, a);
        cs.on[AH_ADV_CENTRE_FOCUS] = false;
        cs.on[AH_ADV_CENTRE_PUNCH] = true;
        cs.param[AH_ADV_CENTRE_PUNCH][3] = 0.f; /* contrast = 0 leaves sides untouched */
        sweep_run(&cs, d);
        for (int i = 0; i < SW_N; ++i) {
            const float side = sw_x[0][i] - sw_x[1][i];
            CHECK(fabsf((a[0][i] - a[1][i]) - side) < 1e-4f);
            CHECK(fabsf((d[0][i] - d[1][i]) - side) < 1e-4f);
        }
        ah_advanced_defaults(&cs);
        cs.on[AH_ADV_ROOM] = true;
        cs.param[AH_ADV_ROOM][3] = 100.f; /* fully wet, so the tail is loud */
        cs.on[AH_ADV_CENTRE_ANCHOR] = true;
        cs.param[AH_ADV_CENTRE_ANCHOR][0] = 100.f;
        sweep_run(&cs, a);
        for (int i = 0; i < SW_N; ++i)
            CHECK(fabsf((a[0][i] + a[1][i]) - (sw_x[0][i] + sw_x[1][i])) < 1e-4f);

        /* (a) Centre Priority leaves the mid exactly unchanged */
        ah_advanced_defaults(&cs);
        cs.on[AH_ADV_CENTRE_PRIORITY] = true;
        sweep_run(&cs, a);
        for (int i = 0; i < SW_N; ++i) {
            const float mid = sw_x[0][i] + sw_x[1][i];
            CHECK(fabsf((a[0][i] + a[1][i]) - mid) < 1e-4f);
        }

        /* (b) Centre Lock and Centre Density leave the side exactly unchanged */
        ah_advanced_defaults(&cs);
        cs.on[AH_ADV_CENTRE_LOCK] = true;
        sweep_run(&cs, a);
        ah_advanced_defaults(&cs);
        cs.on[AH_ADV_CENTRE_DENSITY] = true;
        sweep_run(&cs, d);
        for (int i = 0; i < SW_N; ++i) {
            const float side = sw_x[0][i] - sw_x[1][i];
            CHECK(fabsf((a[0][i] - a[1][i]) - side) < 1e-4f);
            CHECK(fabsf((d[0][i] - d[1][i]) - side) < 1e-4f);
        }

        /* (c) Centre Balance on a mono input with trim +3 and max 6:
         * over the last half second, the L/R RMS ratio in dB is within 0.5 of +3 */
        for (int i = 0; i < SW_N; ++i)
            sw_x[1][i] = sw_x[0][i];
        ah_advanced_defaults(&cs);
        cs.on[AH_ADV_CENTRE_BALANCE] = true;
        cs.param[AH_ADV_CENTRE_BALANCE][0] = 6.f; /* max */
        cs.param[AH_ADV_CENTRE_BALANCE][1] = 1.f; /* speed, seconds */
        cs.param[AH_ADV_CENTRE_BALANCE][2] = 3.f; /* trim */
        sweep_run(&cs, a);
        float rms_l = 0.f, rms_r = 0.f;
        for (int i = SW_N - SW_RATE / 2; i < SW_N; ++i) {
            rms_l += a[0][i] * a[0][i];
            rms_r += a[1][i] * a[1][i];
        }
        const float ratio_db = 20.f * log10f(sqrtf(rms_l) / (sqrtf(rms_r) + 1e-12f));
        CHECK(fabsf(ratio_db - 3.f) < 0.5f);

        /* It also has to learn: a centre 3 dB down on the right comes out level. */
        for (int i = 0; i < SW_N; ++i)
            sw_x[1][i] = 0.7f * sw_x[0][i];
        cs.param[AH_ADV_CENTRE_BALANCE][2] = 0.f; /* trim */
        sweep_run(&cs, a);
        rms_l = rms_r = 0.f;
        for (int i = SW_N - SW_RATE / 2; i < SW_N; ++i) {
            rms_l += a[0][i] * a[0][i];
            rms_r += a[1][i] * a[1][i];
        }
        CHECK(fabsf(20.f * log10f(sqrtf(rms_l) / (sqrtf(rms_r) + 1e-12f))) < 0.5f);

        /* (d) Centre Lock boosts a mono signal by more than it boosts independent noise */
        ah_advanced_defaults(&cs);
        cs.on[AH_ADV_CENTRE_LOCK] = true;
        sweep_run(&cs, a);
        float in_mono = 0.f, out_mono = 0.f;
        for (int ch = 0; ch < 2; ++ch) {
            for (int i = SW_SKIP; i < SW_N; ++i) {
                in_mono += sw_x[ch][i] * sw_x[ch][i];
                out_mono += a[ch][i] * a[ch][i];
            }
        }
        const float boost_mono = sqrtf(out_mono / in_mono);

        unsigned s_noise = 54321;
        for (int i = 0; i < SW_N; ++i) {
            sw_x[0][i] = 0.2f * frand(&s_noise);
            sw_x[1][i] = 0.2f * frand(&s_noise);
        }
        sweep_run(&cs, d);
        float in_noise = 0.f, out_noise = 0.f;
        for (int ch = 0; ch < 2; ++ch) {
            for (int i = SW_SKIP; i < SW_N; ++i) {
                in_noise += sw_x[ch][i] * sw_x[ch][i];
                out_noise += d[ch][i] * d[ch][i];
            }
        }
        const float boost_noise = sqrtf(out_noise / in_noise);
        CHECK(boost_mono > boost_noise);

        make_signal();
    }

    /* Real-level punch check: 8 s at 48 kHz, a mix with wide guitars and no limiter,
     * run dry, through default Centre Punch, then through Music's chain. Kick attack
     * and body are the mid under 150 Hz, 0 to 30 ms and 100 to 300 ms after each kick. */
    {
        const int pn = 48000 * 8;
        float *pl = malloc((size_t)pn * sizeof(float));
        float *pr = malloc((size_t)pn * sizeof(float));
        CHECK(pl && pr);
        static const char *const what[5] = { "kick attack/body", "total", "body", "side", "side/mid" };
        double v[3][5]; /* dry, punch, music; in dB, per sample */
        for (int run = 0; run < 3; ++run) {
            unsigned seed = 7;
            float lp1 = 0.f, lp2 = 0.f;
            for (int i = 0; i < pn; ++i) {
                const float t = (float)(i % 24000) / 48000.f;
                const float t2 = (float)((i + 12000) % 24000) / 48000.f;
                const float kick =
                    0.5f * sinf(6.28318530718f * (55.f + 140.f * expf(-t * 35.f)) * t) *
                        expf(-t * 10.f) +
                    0.12f * frand(&seed) * expf(-t * 60.f);
                const float snare = 0.28f * frand(&seed) * expf(-t2 * 20.f) +
                                    0.14f * sinf(6.28318530718f * 190.f * t2) * expf(-t2 * 15.f);
                const float vox =
                    0.10f * sinf(6.28318530718f * 220.f * (float)i / 48000.f +
                                 2.f * sinf(6.28318530718f * 5.f * (float)i / 48000.f));
                const float bass = 0.15f * sinf(6.28318530718f * 55.f * (float)i / 48000.f);
                lp1 += 0.15f * (saw(146.8, i) + saw(147.5, i) - lp1);
                lp2 += 0.15f * (saw(196.0, i) + saw(110.3, i) - lp2);
                const float dry = kick + snare + vox + bass;
                pl[i] = dry + 0.16f * lp1 + 0.04f * frand(&seed);
                pr[i] = dry + 0.16f * lp2 + 0.04f * frand(&seed);
            }
            if (run) {
                AhAdvancedEngine *pe = ah_advanced_create();
                CHECK(pe);
                AhAdvancedState ps;
                ah_advanced_defaults(&ps);
                if (run == 1)
                    ps.on[AH_ADV_CENTRE_PUNCH] = true;
                else
                    ah_advanced_apply_set(&ps, ah_profile_by_id(AH_PROFILE_MUSIC)->adv);
                ah_advanced_apply(pe, &ps, 48000);
                for (int i = 0; i < pn; i += 512)
                    ah_advanced_process_block(pe, pl + i, pr + i,
                                              (uint32_t)(i + 512 <= pn ? 512 : pn - i), 48000);
                ah_advanced_destroy(pe);
            }
            AhBiquad lp;
            AhBiquadMem lm = { 0.0, 0.0 };
            ah_bq_lowpass(&lp, 150.0, 0.707, 48000);
            double e[4] = { 0.0, 0.0, 0.0, 0.0 }; /* attack, body, mid, side */
            for (int i = 0; i < pn; ++i) {
                const double mid = 0.5 * ((double)pl[i] + pr[i]);
                const double side = 0.5 * ((double)pl[i] - pr[i]);
                const double lo = ah_bq_run(&lp, &lm, mid);
                const int ph = i % 24000;
                if (i < 48000 * 2)
                    continue;
                e[0] += ph < 1440 ? lo * lo : 0.0;
                e[1] += ph >= 4800 && ph < 14400 ? lo * lo : 0.0;
                e[2] += mid * mid;
                e[3] += side * side;
            }
            /* 12 kicks in the 6 s measured. */
            v[run][0] = 10.0 * log10((e[0] / 1440.0) / (e[1] / 9600.0));
            v[run][1] = 10.0 * log10((e[2] + e[3]) / (pn - 48000 * 2));
            v[run][2] = 10.0 * log10(e[1] / (12 * 9600.0));
            v[run][3] = 10.0 * log10(e[3] / (pn - 48000 * 2));
            v[run][4] = 10.0 * log10(e[3] / e[2]);
        }
        free(pl);
        free(pr);
        if (argc > 1 && strcmp(argv[1], "-v") == 0)
            for (int k = 0; k < 5; ++k)
                printf("%-16s dry=%8.3f punch=%8.3f (%+.3f) music=%8.3f (%+.3f) dB\n", what[k],
                       v[0][k], v[1][k], v[1][k] - v[0][k], v[2][k], v[2][k] - v[0][k]);
        /* Default Centre Punch: a harder kick that costs no level, body or side. */
        CHECK(v[1][0] - v[0][0] >= 1.0);
        CHECK(v[1][1] - v[0][1] >= -0.2);
        CHECK(v[1][2] - v[0][2] >= -0.3);
        CHECK(fabs(v[1][3] - v[0][3]) <= 0.05);
        /* Music: no quieter, no narrower, and the kick still lands harder. */
        CHECK(v[2][1] - v[0][1] >= -0.1);
        CHECK(v[2][4] - v[0][4] >= 0.0);
        CHECK(v[2][0] - v[0][0] >= 1.0);
    }

    /* Pass -v to print how much each control moves the sound. */
    check_every_control(argc > 1 && strcmp(argv[1], "-v") == 0);

    CHECK(remove(path) == 0);
    CHECK(test_rmdir(config_dir) == 0);
    puts("All advanced DSP checks passed.");
    return 0;
}
