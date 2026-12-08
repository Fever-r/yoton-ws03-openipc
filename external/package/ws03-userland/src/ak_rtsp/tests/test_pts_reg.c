/* Host test for pts_reg.h: the /sub (ch1) timestamp regularizer.
 *
 * The cases below replay, as deterministic integer sequences, what a
 * multi-session stress run produced on a flashed image:
 *
 *   - steady 30.000 fps and 30.0075 fps with whole-millisecond kernel stamps
 *     (the kernel clock has 1 ms resolution, so the true period shows up as
 *     33/33/34 ms patterns);
 *   - the live failure itself: frame N stamped T(N+1) because a kernel
 *     IRQ-off section delayed frame-start past vertical blanking, which a
 *     player sees as a (67-70 ms, 0.0 ms) PTS pair with seq_no continuous
 *     (14 such pairs in one 30 s window on the SC4336 unit, some back to back);
 *   - 30 <-> 24 fps day/night switches, 50 Hz 25 fps, and the 24 fps
 *     (83 ms, 0.0 ms) displaced pair;
 *   - a real encoder drop (seq_delta 2), an idle-skip resume (seq_delta 100),
 *     a sustained timeline shift, and uint32 seq_no wraparound.
 *
 * Build/run: tests/run_rtsp_tests.sh (run_standalone test_pts_reg).
 */
#include <stdint.h>
#include <stdio.h>

#include "pts_reg.h"

static int fails;
static int checks;

#define CHECK(c) do {                                                          \
        checks++;                                                              \
        if (!(c)) {                                                            \
            printf("FAIL line %d: %s\n", __LINE__, #c);                        \
            fails++;                                                           \
        }                                                                      \
    } while (0)

#define CHECK_MSG(c, fmt, ...) do {                                            \
        checks++;                                                              \
        if (!(c)) {                                                            \
            printf("FAIL line %d: %s [" fmt "]\n", __LINE__, #c, __VA_ARGS__); \
            fails++;                                                           \
        }                                                                      \
    } while (0)

/* ------------------------------------------------------------------ runner */
typedef struct {
    pts_reg_t reg;
    int64_t   last_out;
    int64_t   min_step;
    int64_t   max_step;
    int64_t   max_drift;
    uint32_t  frames;
    int       monotonic;
} run_t;

static void run_reset(run_t *r)
{
    pts_reg_init(&r->reg);
    r->last_out = 0;
    r->min_step = INT64_MAX;
    r->max_step = INT64_MIN;
    r->max_drift = 0;
    r->frames = 0;
    r->monotonic = 1;
}

/* Start a new measurement window without touching the learned state. */
static void run_window(run_t *r)
{
    r->min_step = INT64_MAX;
    r->max_step = INT64_MIN;
    r->max_drift = 0;
    r->frames = 0;
}

static int64_t push(run_t *r, uint32_t seq, int64_t raw_us)
{
    int64_t out = pts_reg_update(&r->reg, seq, raw_us);
    int64_t step = out - r->last_out;
    int64_t drift = out > raw_us ? out - raw_us : raw_us - out;

    if (r->frames > 0) {
        if (step <= 0)
            r->monotonic = 0;
        if (step < r->min_step)
            r->min_step = step;
        if (step > r->max_step)
            r->max_step = step;
    }
    if (drift > r->max_drift)
        r->max_drift = drift;
    r->last_out = out;
    r->frames++;
    return out;
}

/* Whole-millisecond kernel stamp for frame i at a given rate, in us. */
static int64_t ms_stamp(int64_t t0_ms, int i, int64_t period_us)
{
    return (t0_ms + (i * period_us + 500) / 1000) * 1000;
}

static void check_steps(run_t *r, int64_t lo, int64_t hi, const char *what)
{
    CHECK_MSG(r->min_step >= lo && r->max_step <= hi,
              "%s: steps %lld..%lld us outside %lld..%lld", what,
              (long long)r->min_step, (long long)r->max_step,
              (long long)lo, (long long)hi);
}

/* --------------------------------------------------- 1. steady 30.000 fps */
static void test_steady_30(void)
{
    static run_t r;
    int i;

    run_reset(&r);
    for (i = 0; i < 1800; i++)
        push(&r, (uint32_t)i, ms_stamp(1000000, i, 33333));

    CHECK(r.monotonic);
    CHECK(r.reg.regularized == 0);       /* nothing to reject: no false hits */
    CHECK_MSG(r.reg.inliers >= 1780, "inliers %u", r.reg.inliers);
    /* Skip the first 30 frames: the learned period settles there. */
    run_window(&r);
    for (i = 1800; i < 2700; i++)
        push(&r, (uint32_t)i, ms_stamp(1000000, i, 33333));
    check_steps(&r, 32000, 35000, "30.000 fps");
    CHECK_MSG(r.max_drift < 2000, "30.000 fps drift %lld us", (long long)r.max_drift);
    CHECK_MSG(r.reg.period_us >= 33000 && r.reg.period_us <= 34000,
              "30.000 fps period %d", r.reg.period_us);
    printf("30.000 fps (33/33/34 ms stamps): steps %lld..%lld us, drift %lld us, "
           "period %d us\n", (long long)r.min_step, (long long)r.max_step,
           (long long)r.max_drift, r.reg.period_us);
}

/* ------------------------------------------- 2. steady 30.0075 fps (SC4336) */
static void test_steady_sc4336(void)
{
    static run_t r;
    int i;

    run_reset(&r);
    for (i = 0; i < 2700; i++)
        push(&r, (uint32_t)i, ms_stamp(1000000, i, 33325));

    CHECK(r.monotonic);
    CHECK(r.reg.regularized == 0);
    run_window(&r);
    for (i = 2700; i < 3600; i++)
        push(&r, (uint32_t)i, ms_stamp(1000000, i, 33325));
    check_steps(&r, 32000, 35000, "30.0075 fps");
    CHECK_MSG(r.max_drift < 2000, "30.0075 fps drift %lld us", (long long)r.max_drift);
    printf("30.0075 fps (SC4336): steps %lld..%lld us, drift %lld us\n",
           (long long)r.min_step, (long long)r.max_step, (long long)r.max_drift);
}

/* -------------------------------------- 3. the exact live /sub failure pair */
/* Frame N is stamped with frame N+1's capture time because a kernel IRQ-off
 * section delayed frame-start past vertical blanking.  seq_no is continuous
 * and no frame is lost, so the only symptom is the PTS pair. */
static const int g_displaced[] = {
    60, 61,                    /* back-to-back pair  */
    120,                       /* single             */
    200, 240,                  /* singles            */
    300, 301,                  /* back-to-back pair  */
    400,                       /* single             */
    500, 540, 580,             /* three singles      */
    620, 621,                  /* back-to-back pair  */
    700, 780, 860,             /* three singles      */
};
#define N_DISPLACED ((int)(sizeof g_displaced / sizeof g_displaced[0]))

static int64_t live_raw(int i, int *next)
{
    int64_t raw = ms_stamp(1000000, i, 33333);
    if (*next < N_DISPLACED && g_displaced[*next] == i) {
        raw = ms_stamp(1000000, i + 1, 33333);   /* T(N+1) */
        (*next)++;
    }
    return raw;
}

static void test_live_signature(void)
{
    static run_t r;
    int i, k = 0;

    run_reset(&r);
    for (i = 0; i < 900; i++)
        push(&r, (uint32_t)i, live_raw(i, &k));
    CHECK(k == N_DISPLACED);
    CHECK(r.monotonic);
    CHECK_MSG(r.reg.regularized == (uint32_t)N_DISPLACED,
              "regularized %u of %d", r.reg.regularized, N_DISPLACED);
    CHECK_MSG(r.reg.resyncs == 0, "resyncs %u", r.reg.resyncs);
    check_steps(&r, 25000, 40000, "live signature");
    {
        /* A rejected stamp legitimately puts out one period behind raw for a
         * frame; what must not happen is accumulated drift afterwards. */
        int64_t final_drift = r.last_out > r.reg.prev_raw_us
                            ? r.last_out - r.reg.prev_raw_us
                            : r.reg.prev_raw_us - r.last_out;
        CHECK_MSG(final_drift < 2000, "live signature final drift %lld us",
                  (long long)final_drift);
    }

    /* Re-walk the emitted timeline and count what a player would see. */
    {
        pts_reg_t replay;
        int64_t prev = 0, min_s = INT64_MAX, max_s = INT64_MIN;
        int gaps_gt60 = 0, dups = 0, back = 0;

        pts_reg_init(&replay);
        k = 0;
        for (i = 0; i < 900; i++) {
            int64_t out = pts_reg_update(&replay, (uint32_t)i, live_raw(i, &k));
            if (i > 0) {
                int64_t s = out - prev;
                if (s < min_s) min_s = s;
                if (s > max_s) max_s = s;
                if (s == 0) dups++;
                if (s < 0) back++;
                if (s > 60000) gaps_gt60++;
            }
            prev = out;
        }
        CHECK(dups == 0);
        CHECK(back == 0);
        CHECK(gaps_gt60 == 0);
        CHECK_MSG(min_s >= 25000, "replay min step %lld", (long long)min_s);
        CHECK_MSG(max_s <= 40000, "replay max step %lld", (long long)max_s);
        printf("live signature: %d displaced frames, 0 duplicate, 0 >60 ms, "
               "steps %lld..%lld us\n", N_DISPLACED,
               (long long)min_s, (long long)max_s);
    }
}

/* ---------------------------- 4. day/night and 50 Hz rate transitions */
static const int64_t g_rates[] = { 33333, 41667, 33333, 40000, 41667, 33333 };
#define N_RATES ((int)(sizeof g_rates / sizeof g_rates[0]))

static void test_rate_transitions(void)
{
    static run_t r;
    int s, i, seq = 0;
    int64_t t = 1000000;

    run_reset(&r);
    for (s = 0; s < N_RATES; s++) {
        for (i = 0; i < 120; i++, seq++) {
            push(&r, (uint32_t)seq, t);
            t += g_rates[s];
        }
        if (s == 0)
            continue;                     /* the first segment starts cold */
        /* Convergence window: the first 40 frames at the new rate.  Only
         * frames 20..39 must already sit inside 2 ms of the raw clock. */
        {
            int64_t tail = 0;
            for (i = 0; i < 40; i++, seq++) {
                int64_t out = push(&r, (uint32_t)seq, t);
                int64_t d = out > t ? out - t : t - out;
                if (i >= 20 && d > tail)
                    tail = d;
                t += g_rates[s];
            }
            CHECK_MSG(tail < 2000, "transition %d tail drift %lld us",
                      s, (long long)tail);
        }
    }
    CHECK(r.monotonic);
    CHECK_MSG(r.reg.regularized == 0, "false rejections %u", r.reg.regularized);
    CHECK_MSG(r.reg.resyncs == 0, "resyncs %u", r.reg.resyncs);
    printf("rate transitions 30/24/30/25/24/30: 0 false rejections, "
           "period %d us\n", r.reg.period_us);
}

/* A transition must converge to |out-raw| < 2 ms within ~20 frames.  Checked
 * frame by frame so a slow tail cannot hide behind an average. */
static void test_transition_convergence(void)
{
    static const struct { int64_t from, to; } cases[] = {
        { 33333, 41667 },   /* day -> night    */
        { 41667, 33333 },   /* night -> day    */
        { 33333, 40000 },   /* 60 Hz -> 50 Hz  */
        { 40000, 33333 },   /* 50 Hz -> 60 Hz  */
    };
    unsigned c;

    for (c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        static run_t r;
        int64_t t = 1000000;
        int i, seq = 0;
        int64_t drift20 = -1, drift_max = 0;

        run_reset(&r);
        for (i = 0; i < 120; i++, seq++) {
            push(&r, (uint32_t)seq, t);
            t += cases[c].from;
        }
        for (i = 0; i < 60; i++, seq++) {
            int64_t raw = t;
            int64_t out = push(&r, (uint32_t)seq, raw);
            int64_t d = out > raw ? out - raw : raw - out;

            if (i == 19)
                drift20 = d;
            if (i >= 19 && d > drift_max)
                drift_max = d;
            t += cases[c].to;
        }
        CHECK_MSG(drift20 >= 0 && drift20 < 2000,
                  "transition %lld -> %lld: drift at frame 20 = %lld us",
                  (long long)cases[c].from, (long long)cases[c].to,
                  (long long)drift20);
        CHECK_MSG(drift_max < 2000,
                  "transition %lld -> %lld: later drift %lld us",
                  (long long)cases[c].from, (long long)cases[c].to,
                  (long long)drift_max);
        CHECK_MSG(r.monotonic, "transition %lld -> %lld not monotonic",
                  (long long)cases[c].from, (long long)cases[c].to);
        CHECK_MSG(r.reg.regularized == 0,
                  "transition %lld -> %lld false rejection",
                  (long long)cases[c].from, (long long)cases[c].to);
        printf("transition %5lld -> %5lld us: drift@20 = %lld us, "
               "later max = %lld us, period %d us\n",
               (long long)cases[c].from, (long long)cases[c].to,
               (long long)drift20, (long long)drift_max, r.reg.period_us);
    }
}

/* ------------------------------- 5. 24 fps displaced pair (83 ms, 0.0 ms) */
static void test_night_displaced_pair(void)
{
    static const int displaced[] = { 50, 51, 150 };
    const int n_disp = (int)(sizeof displaced / sizeof displaced[0]);
    static run_t r;
    int i, k = 0;

    run_reset(&r);
    for (i = 0; i < 300; i++) {
        int64_t raw = ms_stamp(1000000, i, 41667);
        if (k < n_disp && displaced[k] == i) {
            raw = ms_stamp(1000000, i + 1, 41667);
            k++;
        }
        push(&r, (uint32_t)i, raw);
    }
    CHECK(k == n_disp);
    CHECK(r.monotonic);
    CHECK_MSG(r.reg.regularized == (uint32_t)n_disp,
              "24 fps regularized %u of %d", r.reg.regularized, n_disp);
    check_steps(&r, 36000, 48000, "24 fps displaced");
    CHECK_MSG(r.reg.period_us >= 41000 && r.reg.period_us <= 42000,
              "24 fps period %d", r.reg.period_us);
    {
        int64_t final_drift = r.last_out > r.reg.prev_raw_us
                            ? r.last_out - r.reg.prev_raw_us
                            : r.reg.prev_raw_us - r.last_out;
        CHECK_MSG(final_drift < 2000, "24 fps final drift %lld us",
                  (long long)final_drift);
    }
    printf("24 fps displaced pair (83 ms, 0.0 ms): %d absorbed, steps "
           "%lld..%lld us, period %d us\n", n_disp,
           (long long)r.min_step, (long long)r.max_step, r.reg.period_us);
}

/* ------------------------------------------------ 6. a real encoder drop */
static void test_true_drop(void)
{
    static run_t r;
    int i, seq = 0;
    int64_t t = 1000000, step_at_drop = 0, prev_out;

    run_reset(&r);
    for (i = 0; i < 120; i++) {
        prev_out = r.last_out;
        push(&r, (uint32_t)seq, t);
        if (i == 50) {
            /* one frame never reached the process: seq and time both skip */
            seq += 2;
            t += 66666;
            continue;
        }
        if (i == 51)
            step_at_drop = r.last_out - prev_out;
        seq++;
        t += 33333;
    }
    CHECK_MSG(step_at_drop >= 64666 && step_at_drop <= 68666,
              "drop step %lld us", (long long)step_at_drop);
    CHECK_MSG(r.reg.resyncs == 1, "drop resyncs %u", r.reg.resyncs);
    CHECK(r.monotonic);
    printf("true drop (seq_delta 2, raw_delta 67 ms): emitted %lld ms step, "
           "not hidden\n", (long long)(step_at_drop / 1000));
}

/* ------------------------------------------- 7. idle-skip resume */
static void test_idle_resume(void)
{
    static run_t r;
    int i, seq = 0;
    int64_t t = 1000000, step = 0, raw_step = 0;

    run_reset(&r);
    for (i = 0; i < 60; i++, seq++) {
        push(&r, (uint32_t)seq, t);
        t += 33333;
    }
    pts_reg_skip(&r.reg);          /* no viewer: the pump released frames */
    t += 3333 * 1000;              /* 3.333 s of skipped frames          */
    seq += 100;
    for (i = 0; i < 60; i++, seq++) {
        int64_t prev = r.last_out, prev_raw = r.reg.prev_raw_us;
        push(&r, (uint32_t)seq, t);
        if (i == 0) {
            step = r.last_out - prev;
            raw_step = t - prev_raw;
        }
        t += 33333;
    }
    CHECK_MSG(raw_step >= 3333 * 1000, "resume raw step %lld us",
              (long long)raw_step);
    CHECK_MSG(step == raw_step, "resume step %lld != raw step %lld us",
              (long long)step, (long long)raw_step);
    CHECK(r.monotonic);
    CHECK_MSG(r.reg.resyncs == 1, "resume resyncs %u", r.reg.resyncs);
    printf("idle-skip resume (seq_delta 100): resynced in one %lld ms step\n",
           (long long)(step / 1000));
}

/* --------------------------- 8. sustained timeline shift (>= 4 outliers) */
/* An ISP reset moves the clock by +100 ms with no seq jump.  The state adopts
 * the new phase, but in capped catch-up steps (<= 1.5 periods) that the
 * inlier loop finishes, so a sustained shift never emits an oversized jump. */
static void test_sustained_shift(void)
{
    static run_t r;
    int i, seq = 0;
    int64_t t = 1000000;

    run_reset(&r);
    for (i = 0; i < 200; i++, seq++) {
        push(&r, (uint32_t)seq, t);
        t += (i == 50) ? 133333 : 33333;   /* +100 ms between frames 50,51 */
    }
    CHECK_MSG(r.reg.resyncs >= 1, "shift resyncs %u", r.reg.resyncs);
    CHECK(r.monotonic);
    CHECK_MSG(r.max_step <= 33333 + 33333 / 2 + 1000,
              "catch-up step %lld us", (long long)r.max_step);
    {
        int64_t peak = r.max_step;
        /* After the catch-up the cadence and the offset are normal again. */
        run_window(&r);
        for (i = 200; i < 260; i++, seq++) {
            push(&r, (uint32_t)seq, t);
            t += 33333;
        }
        check_steps(&r, 32000, 35000, "after sustained shift");
        CHECK_MSG(r.max_drift < 2000, "shift drift %lld us",
                  (long long)r.max_drift);
        printf("sustained shift (+100 ms): %u capped catch-ups (peak %lld us), "
               "then %lld..%lld us steps\n", r.reg.resyncs, (long long)peak,
               (long long)r.min_step, (long long)r.max_step);
    }
}

/* -------------- 9. the shared capture clock steps and stays there */
/* Seen live on an SC3336 board during a multi-session stress run: ch0's own
 * ts_gaps went up by one, with a single 66 ms step on BOTH streams, no frame
 * lost and no seq gap.  The ch1 state must absorb a one or two period clock
 * step without ever emitting a >60 ms step, and close the offset again within
 * a few frames. */
static void test_clock_step(void)
{
    int step_p;

    for (step_p = 1; step_p <= 2; step_p++) {
        static run_t r;
        int i, seq = 0;
        int64_t t = 1000000, drift_at_20 = 0;

        run_reset(&r);
        for (i = 0; i < 200; i++, seq++) {
            int64_t out;
            out = push(&r, (uint32_t)seq, t);
            if (i == 100) {
                int64_t d = out > t ? out - t : t - out;
                drift_at_20 = d;
            }
            t += 33333;
            if (i == 80)
                t += (int64_t)step_p * 33333;
        }
        CHECK(r.monotonic);
        CHECK_MSG(r.max_step <= 60000, "clock +%dP max step %lld us", step_p,
                  (long long)r.max_step);
        CHECK_MSG(drift_at_20 >= 0 && drift_at_20 < 2000,
                  "clock +%dP drift at frame 20 = %lld us", step_p,
                  (long long)drift_at_20);
        printf("shared clock step +%dP: max step %lld us, drift@20 %lld us\n",
               step_p, (long long)r.max_step, (long long)drift_at_20);
    }
}

/* ----------------------------------------- 10. uint32 seq_no wraparound */
static void test_seq_wrap(void)
{
    static run_t r;
    uint32_t seq = 0xFFFFFFF0u;
    int i;
    int64_t t = 1000000;

    run_reset(&r);
    for (i = 0; i < 40; i++) {
        push(&r, seq, t);
        seq++;
        t += 33333;
    }
    CHECK(r.monotonic);
    check_steps(&r, 32000, 35000, "seq wrap");
    CHECK_MSG(r.reg.stale == 0, "wrap counted as stale %u", r.reg.stale);
    printf("uint32 seq wrap 0xFFFFFFFF -> 0: %lld..%lld us steps, monotonic\n",
           (long long)r.min_step, (long long)r.max_step);
}

/* ---------------------------------- 11. defensive cases and cold locking */
static void test_edges(void)
{
    static run_t r;
    pts_reg_stats_t st;

    /* First frame displaced forward: it anchors the timeline one period ahead,
     * the repeated stamp is rejected, and the four-outlier rule realigns the
     * output to the raw clock within a few frames without ever going back. */
    run_reset(&r);
    push(&r, 10, 1000000);
    push(&r, 11, 1000000);        /* same stamp: frame 10 was displaced */
    CHECK(r.monotonic);
    CHECK_MSG(r.reg.regularized == 1, "first-frame regularized %u",
              r.reg.regularized);
    {
        int i;
        int64_t t = 1033333;
        for (i = 0; i < 12; i++) {
            push(&r, (uint32_t)(12 + i), t);
            t += 33333;
        }
        run_window(&r);
        for (i = 0; i < 30; i++) {
            push(&r, (uint32_t)(24 + i), t);
            t += 33333;
        }
    }
    CHECK(r.monotonic);
    CHECK_MSG(r.max_drift < 2000, "realign drift %lld us", (long long)r.max_drift);

    /* A repeated seq_no must still advance, never duplicate. */
    run_reset(&r);
    push(&r, 20, 1000000);
    push(&r, 21, 1033333);
    push(&r, 21, 1033333);                  /* same seq again */
    CHECK(r.monotonic);
    CHECK_MSG(r.reg.stale == 1, "stale %u", r.reg.stale);

    /* A 25 fps stream must snap its period on the first clean step, not spend
     * frames learning from the 30 fps default. */
    run_reset(&r);
    push(&r, 0, 1000000);
    push(&r, 1, 1040000);
    CHECK_MSG(r.reg.period_us == 40000, "25 fps period %d", r.reg.period_us);
    push(&r, 2, 1080000);
    push(&r, 3, 1120000);
    check_steps(&r, 39000, 41000, "25 fps from cold");

    pts_reg_stats(&r.reg, &st);
    CHECK(st.period_us == r.reg.period_us);
    CHECK(st.inliers == r.reg.inliers);
    CHECK(st.regularized == r.reg.regularized);
    printf("edge cases: displaced first frame realigns, repeated seq advances, "
           "cold 25 fps locks on the first step\n");
}

int main(void)
{
    test_steady_30();
    test_steady_sc4336();
    test_live_signature();
    test_rate_transitions();
    test_transition_convergence();
    test_night_displaced_pair();
    test_true_drop();
    test_idle_resume();
    test_sustained_shift();
    test_clock_step();
    test_seq_wrap();
    test_edges();

    printf("test_pts_reg: %d checks, %d failed\n", checks, fails);
    if (fails)
        return 1;
    puts("test_pts_reg: all checks passed");
    return 0;
}
