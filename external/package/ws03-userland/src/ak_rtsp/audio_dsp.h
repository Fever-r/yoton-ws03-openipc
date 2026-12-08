#ifndef WS03_AUDIO_DSP_H
#define WS03_AUDIO_DSP_H

#include <stddef.h>
#include <stdint.h>

struct audio_biquad {
    int x1, x2, y1, y2;
};

/* Output history kept in Q8: a high-Q notch or a low corner frequency puts
 * the poles close to the unit circle, and rounding the history to whole
 * samples would add audible noise right at the frequency being removed. */
struct audio_biquad_hq {
    int32_t x1, x2, y1, y2;
};

/* Most notch sections any profile may carry. The state below is sized for it,
 * so a profile row never needs a new field to gain a section. */
#define AUDIO_NOTCH_MAX 6

/* Per-sensor audio profile (one row per SensorProfile, ak_rtsp.h). Everything
 * that was measured on one sensor module and must not leak into the other
 * lives here: which fixed tones to notch, where the expander threshold sits
 * relative to that unit's noise floor, and the analog gain. The runtime keys
 * (audio.voice_filter / notch / gate_level / mic_gain) start from these
 * values and can still be overridden live; the profile is only the default. */
struct audio_profile {
    const char *name;           /* log / audio.profile key                    */
    unsigned    n_notch;        /* sections used in `notch`, <= AUDIO_NOTCH_MAX */
    const int32_t (*notch)[5];  /* Q28 {b0,b1,b2,a1,a2}, run in order         */
    int         voice_filter;   /* default audio.voice_filter                 */
    int         notch_on;       /* default audio.notch                        */
    int         gate_level;     /* default audio.gate_level, PCM peak units   */
    int         gate_floor;     /* expander gain at zero level, Q12 (512 = -18 dB) */
    int         mic_gain;       /* analog mic gain written at start-up, 0..7  */
};

struct audio_dsp {
    struct audio_biquad_hq hp1, hp2, n[AUDIO_NOTCH_MAX];
    struct audio_biquad low;
    int gain, voice_active, notch_active, gate_active;
};

static inline int audio_i16(int x)
{
    return x > 32767 ? 32767 : x < -32768 ? -32768 : x;
}

/* Q12 Butterworth at 8 kHz. The sum of absolute coefficients is < 32768,
 * so even saturated histories fit a 32-bit multiply/accumulate. */
static inline int audio_biquad(struct audio_biquad *s, int x,
                              int b0, int b1, int a1, int a2)
{
    int v = b0 * (x + s->x2) + b1 * s->x1 + a1 * s->y1 + a2 * s->y2;
    /* Symmetric rounding avoids a bias towards negative samples. */
    int y = audio_i16(v < 0 ? -((-v + 2048) >> 12) : (v + 2048) >> 12);
    s->x2 = s->x1; s->x1 = x;
    s->y2 = s->y1; s->y1 = y;
    return y;
}

/* c = {b0, b1, b2, a1, a2} in Q28 (RBJ form, a0 = 1):
 * y = b0 x + b1 x1 + b2 x2 - a1 y1 - a2 y2. |c| < 2^30 and |x| <= 2^15,
 * |y1| <= 2^23 (Q8), so every product and the sum stay below 2^56. */
static inline int audio_biquad_hq(struct audio_biquad_hq *s, int x, const int32_t c[5])
{
    int64_t acc = ((int64_t)c[0] * x + (int64_t)c[1] * s->x1 + (int64_t)c[2] * s->x2) * 256
                - (int64_t)c[3] * s->y1 - (int64_t)c[4] * s->y2;
    int64_t yq = (acc + (1LL << 27)) >> 28;
    if (yq > 32767 * 256) yq = 32767 * 256;
    if (yq < -32768 * 256) yq = -32768 * 256;
    s->x2 = s->x1; s->x1 = x;
    s->y2 = s->y1; s->y1 = (int32_t)yq;
    return audio_i16((int)((yq + 128) >> 8));
}

/* 8 kHz coefficients, computed with the RBJ cookbook formulas and checked
 * against the float design in tests/test_audio_dsp.c.
 * Voice high-pass: 4th-order Butterworth at 300 Hz (two sections, Q 0.5412
 * and 1.3066). On the reference unit the hum below 300 Hz is a set of
 * lines at multiples of the frame rate (30 fps by day, 24 at night), so a
 * steep high-pass works at any frame rate where fixed notches would not.
 * Shared by every profile: the corner was swept 300..450 Hz on SC4336 and
 * moved its quiet floor by only 0.5 dBA at 400 Hz, not worth the voice body. */
static const int32_t AUDIO_HP300_A[5] = { 217761263, -435522527, 217761263, -429421479, 173188118 };
static const int32_t AUDIO_HP300_B[5] = { 243016929, -486033857, 243016929, -479225218, 224407040 };

/* ---- SC3336: the ov13 chain, unchanged -----------------------------------
 * Notches for two lines whose frequency does not follow the frame rate on
 * the reference unit: 2547 Hz (Q 16; the line sat at 2544-2550 Hz) and
 * 238.6 Hz (Q 10; lines at 237.0 and 240.2 Hz). The sections keep the order
 * and the arithmetic they had, so this profile is bit-identical to ov13. */
static const int32_t AUDIO_NOTCH_SC3336[2][5] = {
    /* 2547.00 Hz  Q 16 */ { 261019825,  217439337, 261019825,  217439337, 253604194 },
    /*  238.60 Hz  Q 10 */ { 265958042, -522603666, 265958042, -522603666, 263480628 },
};
#define AUDIO_NOTCH2547 AUDIO_NOTCH_SC3336[0]
#define AUDIO_NOTCH238  AUDIO_NOTCH_SC3336[1]

/* ---- SC4336: lines measured on that module ------------------------------
 * Phase-1 captures (2026-12-07, 5 s L16 at analog gain 2, both units):
 *  - The 2.5 kHz pair is frame-rate harmonics, 83x and 84x the sensor frame
 *    rate: day 30.0075 fps (VTS 1333 at 40000 lines/s) -> 2490.6 / 2520.6 Hz;
 *    night 23.995 fps -> 2495.5 / 2519.5 Hz (104x, 105x). One notch per line
 *    pair, centred between the day and night position, so a 24 <-> 30 fps
 *    switch needs no re-tune: >= 26 dB at every one of the four positions.
 *    Tuned for 60 Hz mains (30/24 fps); a 50 Hz install runs 25 fps and
 *    moves these lines.
 *  - 240.0 Hz (8x frame rate, same on both fps) was only -18.6 dB with the
 *    238.6 Hz notch; centred on the line it is a clean cut.
 *  - 414.47 and 473.68 Hz are the strongest lines left after the high-pass
 *    (members of a 59.2 Hz comb, +-0.04 Hz stable, on both units). They
 *    reach -4.4 and -6.9 dB tone-to-critical-band-noise on SC4336, the nearest
 *    to audible; 296/355/360/533 Hz stay at <= -9 dB (masked) and are left.
 * Designed with the RBJ notch formulas, rounded to Q28; every |c| < 0.49 x 2^30
 * and every in-notch tone decays to exact zero (tests/test_audio_dsp.c). */
static const int32_t AUDIO_NOTCH_SC4336[5][5] = {
    /* 2493.05 Hz  Q 12 */ { 258463559,  195209640, 258463559,  195209640, 248491662 },
    /* 2520.05 Hz  Q 24 */ { 263399375,  209235998, 263399375,  209235998, 258363294 },
    /*  240.00 Hz  Q 10 */ { 265943811, -522466430, 265943811, -522466430, 263452166 },
    /*  414.47 Hz  Q 30 */ { 267012257, -505979302, 267012257, -505979302, 265589058 },
    /*  473.68 Hz  Q 30 */ { 266818956, -497132965, 266818956, -497132965, 265202456 },
};

/* Gate levels. SC3336: 218 = 3.9x its quiet pre-gate median period peak (56
 * PCM units in the raw replay, 42 live). The SC4336 module's quiet floor is
 * 1.85-1.98x hotter at every percentile (median/p90/p99 83/98/119 vs
 * 42/53/62 live), so the same margin over its own noise is 218 x 1.93 = 421
 * -> 420, and the same gate gain lands on the noise of both modules. The
 * floor is lowered from -18 to -30 dB (Q12 128) for the last 1.5 dB: it only
 * acts between words, so speech loss does not move. Net, on the real
 * captures: SC4336 quiet floor 0.0..+0.8 dBA above SC3336 (PCMU) instead of
 * +4.5..+5.3. */
static const struct audio_profile AUDIO_PROFILE_SC3336 = {
    .name = "sc3336", .n_notch = 2, .notch = AUDIO_NOTCH_SC3336,
    .voice_filter = 1, .notch_on = 1, .gate_level = 218, .gate_floor = 512, .mic_gain = 2,
};
static const struct audio_profile AUDIO_PROFILE_SC4336 = {
    .name = "sc4336", .n_notch = 5, .notch = AUDIO_NOTCH_SC4336,
    .voice_filter = 1, .notch_on = 1, .gate_level = 420, .gate_floor = 128, .mic_gain = 2,
};

static inline void audio_dsp_period(struct audio_dsp *s, const struct audio_profile *p,
                                    int16_t *pcm, size_t n,
                                    int voice, int notch, int gate)
{
    /* The clamp keeps a malformed row from running past the state array. */
    const unsigned nn = !(notch && p) ? 0
                      : p->n_notch > AUDIO_NOTCH_MAX ? AUDIO_NOTCH_MAX : p->n_notch;
    if (voice != s->voice_active) {
        s->hp1 = (struct audio_biquad_hq){0};
        s->hp2 = (struct audio_biquad_hq){0};
        s->low = (struct audio_biquad){0};
        s->voice_active = voice;
    }
    if (notch != s->notch_active) {
        for (unsigned k = 0; k < AUDIO_NOTCH_MAX; k++)
            s->n[k] = (struct audio_biquad_hq){0};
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
        for (unsigned k = 0; k < nn; k++)
            x = audio_biquad_hq(&s->n[k], x, p->notch[k]);
        pcm[i] = (int16_t)x;
        if (x < 0) x = -x;
        if (x > peak) peak = x;
    }
    if (!gate)
        return;

    /* One division per period. Below threshold the gain slopes down to the
     * profile's floor (-18 dB on SC3336), not silence. Open faster than we
     * close to preserve speech onsets without chattering. No buffering
     * beyond the PCM read. */
    const int floor_q12 = p ? p->gate_floor : 512;
    int target = peak >= gate ? 4096 : floor_q12 + peak * (4096 - floor_q12) / gate;
    for (size_t i = 0; i < n; i++) {
        int delta = target - s->gain;
        if (delta > 0)
            s->gain += (delta + 15) >> 4;
        else if (delta < 0)
            s->gain -= (-delta + 255) >> 8;
        pcm[i] = (int16_t)((int32_t)pcm[i] * s->gain / 4096);
    }
}

#endif
