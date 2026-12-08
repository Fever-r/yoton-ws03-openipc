#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "audio_dsp.h"

static const struct audio_profile *const P3 = &AUDIO_PROFILE_SC3336;
static const struct audio_profile *const P4 = &AUDIO_PROFILE_SC4336;

/* RMS gain for a steady sine through the chain, first 4 periods skipped. */
static double tone(const struct audio_profile *p, double hz, int voice, int notch)
{
    struct audio_dsp s = {0};
    int16_t pcm[256];
    double energy = 0;
    for (unsigned block = 0; block < 40; block++) {
        for (unsigned i = 0; i < 256; i++)
            pcm[i] = (int16_t)lrint(8000 * sin(2 * M_PI * hz * (block * 256 + i) / 8000));
        audio_dsp_period(&s, p, pcm, 256, voice, notch, 0);
        if (block >= 4)
            for (int i = 0; i < 256; i++)
                energy += (double)pcm[i] * pcm[i];
    }
    return sqrt(2 * energy / (36 * 256)) / 8000;
}

static void fill(int16_t *pcm, int value)
{
    for (int i = 0; i < 256; i++)
        pcm[i] = (int16_t)(i & 1 ? value : -value);
}

/* Float evaluation of the Q28 tables, against the RBJ design they came from. */
static double design_db(const int32_t c[5], double hz)
{
    double w = 2 * M_PI * hz / 8000, re_n, im_n, re_d, im_d;
    re_n = c[0] + c[1] * cos(w) + c[2] * cos(2 * w);
    im_n = -c[1] * sin(w) - c[2] * sin(2 * w);
    re_d = 268435456.0 + c[3] * cos(w) + c[4] * cos(2 * w);
    im_d = -c[3] * sin(w) - c[4] * sin(2 * w);
    return 10 * log10((re_n * re_n + im_n * im_n) / (re_d * re_d + im_d * im_d));
}

/* Response of a whole notch list at one frequency. */
static double chain_db(const struct audio_profile *p, double hz)
{
    double db = 0;
    for (unsigned k = 0; k < p->n_notch; k++)
        db += design_db(p->notch[k], hz);
    return db;
}

/* RBJ notch (a0 = 1), rounded to Q28 exactly as the tables were generated. */
static void rbj_notch_q28(double f0, double q, int32_t c[5])
{
    double w0 = 2 * M_PI * f0 / 8000, al = sin(w0) / (2 * q), a0 = 1 + al;
    double v[5] = { 1 / a0, -2 * cos(w0) / a0, 1 / a0, -2 * cos(w0) / a0, (1 - al) / a0 };
    for (int i = 0; i < 5; i++)
        c[i] = (int32_t)llround(v[i] * 268435456.0);
}

/* Frozen copy of the ov13 audio_dsp_period() exactly as shipped:
 * two fixed notch sections and the -18 dB expander. The SC3336 profile must
 * reproduce it sample for sample, or the approved SC3336 sound has changed. */
struct legacy_dsp {
    struct audio_biquad_hq hp1, hp2, n1, n2;
    struct audio_biquad low;
    int gain, voice_active, notch_active, gate_active;
};
static void legacy_period(struct legacy_dsp *s, int16_t *pcm, size_t n, int voice, int notch, int gate)
{
    if (voice != s->voice_active) {
        s->hp1 = (struct audio_biquad_hq){0};
        s->hp2 = (struct audio_biquad_hq){0};
        s->low = (struct audio_biquad){0};
        s->voice_active = voice;
    }
    if (notch != s->notch_active) {
        s->n1 = (struct audio_biquad_hq){0};
        s->n2 = (struct audio_biquad_hq){0};
        s->notch_active = notch;
    }
    if (!gate || !s->gate_active)
        s->gain = 4096;
    s->gate_active = gate != 0;
    if (!voice && !notch && !gate)
        return;
    int peak = 0;
    for (size_t i = 0; i < n; i++) {
        int x = pcm[i];
        if (voice) {
            x = audio_biquad_hq(&s->hp1, x, AUDIO_HP300_A);
            x = audio_biquad_hq(&s->hp2, x, AUDIO_HP300_B);
            x = audio_biquad(&s->low, x, 2331, 4662, -3862, -1365);
        }
        if (notch) {
            x = audio_biquad_hq(&s->n1, x, AUDIO_NOTCH2547);
            x = audio_biquad_hq(&s->n2, x, AUDIO_NOTCH238);
        }
        pcm[i] = (int16_t)x;
        if (x < 0) x = -x;
        if (x > peak) peak = x;
    }
    if (!gate)
        return;
    int target = peak >= gate ? 4096 : 512 + peak * (4096 - 512) / gate;
    for (size_t i = 0; i < n; i++) {
        int delta = target - s->gain;
        if (delta > 0)
            s->gain += (delta + 15) >> 4;
        else if (delta < 0)
            s->gain -= (-delta + 255) >> 8;
        pcm[i] = (int16_t)((int32_t)pcm[i] * s->gain / 4096);
    }
}

/* After a loud steady tone, 64 silent periods must decay to exact zero. */
static void assert_decays_to_zero(const struct audio_profile *p, double hz)
{
    struct audio_dsp s = {0};
    int16_t pcm[256];
    for (unsigned block = 0; block < 8; block++) {
        for (unsigned i = 0; i < 256; i++)
            pcm[i] = (int16_t)lrint(20000 * sin(2 * M_PI * hz * (block * 256 + i) / 8000));
        audio_dsp_period(&s, p, pcm, 256, 1, 1, 0);
    }
    for (unsigned block = 0; block < 64; block++) {
        memset(pcm, 0, sizeof(pcm));
        audio_dsp_period(&s, p, pcm, 256, 1, 1, 0);
    }
    for (int i = 0; i < 256; i++)
        assert(pcm[i] == 0);
}

int main(void)
{
    struct audio_dsp s = {0}, chunks = {0};
    int16_t pcm[256], original[256], split[256];
    fill(original, 30000);
    memcpy(pcm, original, sizeof(pcm));
    audio_dsp_period(&s, P3, pcm, 256, 0, 0, 0);
    assert(!memcmp(pcm, original, sizeof(pcm)));
    memcpy(pcm, original, sizeof(pcm));
    audio_dsp_period(&s, P4, pcm, 256, 0, 0, 0);
    assert(!memcmp(pcm, original, sizeof(pcm)));
    puts("PASS exact bypass");

    assert(fabs(design_db(AUDIO_HP300_A, 300) + design_db(AUDIO_HP300_B, 300) + 3.01) < 0.05);
    assert(design_db(AUDIO_NOTCH2547, 2547) < -60 && design_db(AUDIO_NOTCH238, 238.6) < -60);
    assert(fabs(design_db(AUDIO_NOTCH2547, 2400)) < 0.3 && fabs(design_db(AUDIO_NOTCH238, 300)) < 0.25);
    puts("PASS Q28 tables match the 300 Hz Butterworth and the two notch designs");

    /* Profile rows are data a later edit can break silently: bound every field. */
    for (int k = 0; k < 2; k++) {
        const struct audio_profile *p = k ? P4 : P3;
        assert(p->name && p->notch && p->n_notch >= 1 && p->n_notch <= AUDIO_NOTCH_MAX);
        assert(p->mic_gain >= 0 && p->mic_gain <= 7);
        assert(p->gate_level >= 0 && p->gate_level <= 4096);
        assert(p->gate_floor > 0 && p->gate_floor < 4096);
        assert(p->voice_filter == 1 && p->notch_on == 1);
        for (unsigned i = 0; i < p->n_notch; i++) {
            const int32_t *c = p->notch[i];
            for (int j = 0; j < 5; j++)
                assert(llabs((long long)c[j]) < (1LL << 30));   /* Q28 headroom for the 64-bit MAC */
            assert(c[0] == c[2] && c[1] == c[3]);               /* RBJ notch symmetry */
            assert(c[4] > 0 && c[4] < 268435456);               /* poles inside the unit circle */
            /* no section may amplify anywhere: |H| <= 0 dB + a hair for rounding */
            for (double hz = 20; hz < 4000; hz += 7.0)
                assert(design_db(c, hz) < 0.01);
        }
    }
    /* The approved SC3336 coefficients, frozen as literals (ov13): the
     * legacy comparison below shares the header tables, so pin the numbers here. */
    {
        static const int32_t ov13[2][5] = {
            { 261019825,  217439337, 261019825,  217439337, 253604194 },
            { 265958042, -522603666, 265958042, -522603666, 263480628 } };
        static const int32_t ov13_hp[2][5] = {
            { 217761263, -435522527, 217761263, -429421479, 173188118 },
            { 243016929, -486033857, 243016929, -479225218, 224407040 } };
        assert(!memcmp(P3->notch, ov13, sizeof(ov13)));
        assert(!memcmp(AUDIO_HP300_A, ov13_hp[0], sizeof(ov13_hp[0])));
        assert(!memcmp(AUDIO_HP300_B, ov13_hp[1], sizeof(ov13_hp[1])));
    }
    assert(!strcmp(P3->name, "sc3336") && !strcmp(P4->name, "sc4336"));
    assert(P3->n_notch == 2 && P3->gate_level == 218 && P3->gate_floor == 512 && P3->mic_gain == 2);
    assert(P4->n_notch == 5 && P4->gate_level == 420 && P4->gate_floor == 128 && P4->mic_gain == 2);
    puts("PASS profile rows: bounded fields, Q28 headroom, every section passive");

    assert(tone(P3, 72, 1, 0) < 0.01);
    assert(tone(P3, 120, 1, 0) < 0.04);
    assert(tone(P3, 240, 1, 0) > 0.30 && tone(P3, 240, 1, 0) < 0.42);
    assert(tone(P3, 300, 1, 0) > 0.64 && tone(P3, 300, 1, 0) < 0.76);
    assert(tone(P3, 1000, 1, 0) > 0.96 && tone(P3, 1000, 1, 0) < 1.04);
    assert(tone(P3, 3000, 1, 0) > 0.64 && tone(P3, 3000, 1, 0) < 0.76);
    assert(tone(P3, 3800, 1, 0) < 0.06);
    puts("PASS 4th-order 300 Hz high-pass: frame-rate hum lines rejected, speech band kept");

    assert(tone(P3, 2547, 0, 1) < 0.01);
    assert(tone(P3, 2544, 0, 1) < 0.10 && tone(P3, 2550, 0, 1) < 0.10);
    assert(tone(P3, 237, 0, 1) < 0.15 && tone(P3, 240.2, 0, 1) < 0.15);
    assert(tone(P3, 1000, 0, 1) > 0.99 && tone(P3, 2400, 0, 1) > 0.95 && tone(P3, 300, 0, 1) > 0.97);
    puts("PASS SC3336 notches remove 2544-2550 Hz and 237-240 Hz, leave 300 Hz-2.4 kHz");

    /* SC3336 must stay what was approved by ear: identical to the frozen ov13
     * function over a 2.5 s mix of tones, hum, noise and a loud burst, voice/
     * notch/gate on, with a live toggle of each switch part-way through. */
    {
        struct audio_dsp a = {0};
        struct legacy_dsp b = {0};
        uint32_t lcg = 12345;
        long mism = 0;
        for (unsigned block = 0; block < 80; block++) {
            int16_t x[256], y[256];
            for (unsigned i = 0; i < 256; i++) {
                lcg = lcg * 1664525u + 1013904223u;
                double t = block * 256 + i;
                double v = 60 * sin(2 * M_PI * 2547.0 * t / 8000) + 40 * sin(2 * M_PI * 240.0 * t / 8000)
                         + 30 * ((int)(lcg >> 20) - 2048) / 2048.0 * 4
                         + ((block >= 40 && block < 48) ? 9000 * sin(2 * M_PI * 700.0 * t / 8000) : 0);
                x[i] = y[i] = (int16_t)lrint(v);
            }
            int voice = block < 60 ? 1 : 0, notch = block < 70 ? 1 : 0, gate = block < 20 ? 0 : 218;
            audio_dsp_period(&a, P3, x, 256, voice, notch, gate);
            legacy_period(&b, y, 256, voice, notch, gate);
            mism += memcmp(x, y, sizeof(x)) != 0;
        }
        assert(mism == 0);
    }
    puts("PASS SC3336 profile is bit-identical to the shipped ov13 chain (voice, notch, gate, live toggles)");

    /* SC4336: the five sections against an independent float RBJ design. */
    {
        static const struct { double f, q; } want[5] = {
            { 2493.05, 12 }, { 2520.05, 24 }, { 240.0, 10 }, { 414.47, 30 }, { 473.68, 30 } };
        for (int k = 0; k < 5; k++) {
            int32_t c[5];
            rbj_notch_q28(want[k].f, want[k].q, c);
            for (int j = 0; j < 5; j++)
                assert(llabs((long long)c[j] - P4->notch[k][j]) <= 1);
            assert(design_db(P4->notch[k], want[k].f) < -100);
        }
    }
    puts("PASS SC4336 Q28 table matches the float RBJ design (+-1 LSB) and is a null at each centre");

    /* The lines measured on SC4336: frame-rate harmonics by day (30.0075 fps)
     * and night (23.995 fps), the 240 Hz hum, and the shared 59.2 Hz comb. */
    assert(chain_db(P4, 2490.6) < -26 && chain_db(P4, 2495.5) < -26);
    assert(chain_db(P4, 2520.6) < -30 && chain_db(P4, 2519.5) < -30);
    assert(tone(P4, 2490.6, 0, 1) < 0.05 && tone(P4, 2495.5, 0, 1) < 0.05);
    assert(tone(P4, 2520.6, 0, 1) < 0.02 && tone(P4, 2519.5, 0, 1) < 0.02);
    assert(tone(P4, 240.0, 0, 1) < 0.01 && tone(P4, 414.47, 0, 1) < 0.01 && tone(P4, 473.68, 0, 1) < 0.01);
    /* The old 2547 notch missed the SC4336 pair almost entirely (-1.5/-4.6 dB). */
    assert(design_db(AUDIO_NOTCH2547, 2490.6) > -2 && design_db(AUDIO_NOTCH2547, 2520.6) > -5);
    puts("PASS SC4336 notches cut 2490.6/2495.5 by >= 26 dB, 2519.5/2520.6 by >= 30 dB, null 240/414.5/473.7 Hz");

    /* ...and leave speech alone: untouched comb members and the whole speech band. */
    assert(tone(P4, 300, 0, 1) > 0.96 && tone(P4, 355.25, 0, 1) > 0.97 && tone(P4, 360, 0, 1) > 0.97);
    assert(tone(P4, 500, 0, 1) > 0.94 && tone(P4, 600, 0, 1) > 0.99 && tone(P4, 1000, 0, 1) > 0.99);
    assert(tone(P4, 2000, 0, 1) > 0.98 && tone(P4, 2300, 0, 1) > 0.95 && tone(P4, 2400, 0, 1) > 0.85);
    assert(tone(P4, 2600, 0, 1) > 0.86 && tone(P4, 2700, 0, 1) > 0.96 && tone(P4, 3000, 0, 1) > 0.99);
    assert(tone(P4, 1000, 1, 1) > 0.96 && tone(P4, 1000, 1, 1) < 1.04);
    assert(tone(P4, 72, 1, 1) < 0.01 && tone(P4, 3800, 1, 1) < 0.06);
    puts("PASS SC4336 keeps 300 Hz-3 kHz within 1.5 dB and the shared high-pass/low-pass unchanged");

    pcm[0] = INT16_MIN;
    memcpy(split, pcm, sizeof(pcm));
    s = (struct audio_dsp){0};
    audio_dsp_period(&s, P3, pcm, 256, 1, 1, 0);
    audio_dsp_period(&chunks, P3, split, 127, 1, 1, 0);
    audio_dsp_period(&chunks, P3, split + 127, 129, 1, 1, 0);
    assert(!memcmp(pcm, split, sizeof(pcm)));
    pcm[0] = INT16_MIN;
    memcpy(split, pcm, sizeof(pcm));
    s = (struct audio_dsp){0};
    chunks = (struct audio_dsp){0};
    audio_dsp_period(&s, P4, pcm, 256, 1, 1, 0);
    audio_dsp_period(&chunks, P4, split, 127, 1, 1, 0);
    audio_dsp_period(&chunks, P4, split + 127, 129, 1, 1, 0);
    assert(!memcmp(pcm, split, sizeof(pcm)));
    puts("PASS full-scale and split periods preserve filter continuity (both profiles)");

    /* No limit cycle: silence after a loud in-notch tone must reach exact zero,
     * for every line either profile removes. */
    assert_decays_to_zero(P3, 2547);
    assert_decays_to_zero(P3, 238.6);
    static const double lines4[] = { 2490.6, 2495.5, 2493.05, 2519.5, 2520.6, 2520.05, 240.0, 414.47, 473.68 };
    for (unsigned i = 0; i < sizeof(lines4) / sizeof(lines4[0]); i++)
        assert_decays_to_zero(P4, lines4[i]);
    puts("PASS no limit cycle: silence after a loud in-notch tone decays to exact zero (both profiles)");

    /* A NULL row (no profile applied) keeps the shipped fallback behaviour: no notch sections. */
    {
        int16_t a[256], b[256];
        for (int i = 0; i < 256; i++) a[i] = b[i] = (int16_t)lrint(5000 * sin(2 * M_PI * 2547.0 * i / 8000));
        struct audio_dsp x = {0}, y = {0};
        audio_dsp_period(&x, NULL, a, 256, 0, 1, 0);
        audio_dsp_period(&y, P3, b, 256, 0, 0, 0);
        assert(!memcmp(a, b, sizeof(a)));
    }
    puts("PASS a NULL profile runs no notch sections instead of crashing");

    s = (struct audio_dsp){0};
    for (int p = 0; p < 8; p++) {
        fill(pcm, 40);
        audio_dsp_period(&s, P3, pcm, 256, 0, 0, 400);
    }
    assert(pcm[255] > 0 && pcm[255] <= 10);
    fill(pcm, 4000);
    audio_dsp_period(&s, P3, pcm, 256, 0, 0, 400);
    assert(pcm[1] < 2200 && pcm[255] == 4000);
    fill(pcm, 40);
    audio_dsp_period(&s, P3, pcm, 256, 0, 0, 400);
    assert(pcm[1] >= 38 && pcm[255] > 10 && pcm[255] < 30);
    fill(pcm, 40);
    audio_dsp_period(&s, P3, pcm, 256, 0, 0, 0);
    assert(pcm[255] == 40);
    puts("PASS soft expansion, fast opening, slow closing, and live bypass");

    /* The floor is per profile: the same quiet input at the same threshold is
     * expanded to 128/4096 + slope on SC4336 and to 512/4096 + slope on SC3336. */
    {
        int16_t a[256], b[256];
        struct audio_dsp x = {0}, y = {0};
        for (int p = 0; p < 40; p++) {
            fill(a, 40);
            fill(b, 40);
            audio_dsp_period(&x, P4, a, 256, 0, 0, 420);
            audio_dsp_period(&y, P3, b, 256, 0, 0, 420);
        }
        /* steady gain = (floor + 40*(4096-floor)/420)/4096: SC4336 0.1235, SC3336 0.2083 */
        assert(a[255] >= 4 && a[255] <= 5);
        assert(b[255] >= 8 && b[255] <= 9);
        /* at or above the threshold both pass the signal untouched */
        fill(a, 420);
        fill(b, 420);
        audio_dsp_period(&x, P4, a, 256, 0, 0, 420);
        audio_dsp_period(&y, P3, b, 256, 0, 0, 420);
        assert(a[255] == 420 && b[255] == 420);
    }
    puts("PASS expander floor and threshold come from the profile (-30 dB SC4336, -18 dB SC3336)");
    return 0;
}
