#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "ae.h"
#include "ak_ioctls.h"
#include "ak_rtsp.h"
#include "isp.h"
#include "night_engine.h"

/* A memory-only ISP fixture: run the real AE startup/GET-modify-SET path. */
int g_sensor_line_rate, g_mains_hz, g_cfg_fps;
static const SensorProfile profile = { .exp_margin = SENSOR_EXP_MARGIN };
const SensorProfile *g_sensor_profile = &profile;
static uint32_t exposure[0x720 / sizeof(uint32_t)];
static int sent_fps, sent_vts;

int isp_tunnel(uint32_t cmd, void *payload)
{
    if (cmd == ISP_INNER_GET_EXPOSURE)
        memcpy(payload, exposure, sizeof(exposure));
    else if (cmd == ISP_INNER_SET_EXPOSURE)
        memcpy(exposure, payload, sizeof(exposure));
    else
        return -1;
    return 0;
}

void isp_expo_lock(void) {}
void isp_expo_unlock(void) {}
int isp_reapply_awb_ex(void) { return 0; }
int isp_set_frame_rate(int fps, int vts)
{
    sent_fps = fps;
    sent_vts = vts;
    return 0;
}

static night_action_t tick(night_engine_t *e, const night_inputs_t *in, long long ms)
{
    night_decision_t out;
    assert(night_engine_step(e, in, ms, &out) == 0);
    return out.action;
}

static night_inputs_t visible_light(void)
{
    return (night_inputs_t){
        .have_ae = 1, .hw_exp = 512, .hw_sgain = 256, .hw_isp = 256,
        .awb = { .valid = 1, .b9_rg_milli = 1800, .b9_bg_milli = 750 },
        .light_on = 1,
    };
}

/* Begin in night and run the actual day decision, then return at the time
 * that a high-gain dusk scene causes an automatic failed-day flap. */
static long long failed_day(night_engine_t *e, int lock_ms)
{
    night_engine_cfg_t cfg;
    night_engine_defaults(&cfg);
    cfg.lock_ms = lock_ms;
    cfg.auto_day_delay_s = 2;
    cfg.auto_night_delay_s = 1;
    night_engine_init(e, &cfg, 0, 1);
    night_inputs_t in = visible_light();
    assert(tick(e, &in, 1000) == NIGHT_DECIDE_NONE);
    assert(tick(e, &in, 3000) == NIGHT_DECIDE_DAY);
    assert(e->day_entry_pct == 100);

    in.light_on = 0;
    in.awb.valid = 0;
    in.hw_exp = 8192;
    assert(tick(e, &in, 4000) == NIGHT_DECIDE_NONE);
    long long flap_ms = 4000 + lock_ms;
    assert(tick(e, &in, flap_ms) == NIGHT_DECIDE_NIGHT);
    night_metrics_t m;
    night_engine_metrics(e, flap_ms, &m);
    assert(e->state == 1 && m.night_day_raise_pct == 75 && m.night_flap_penalty == 2);
    return flap_ms;
}

static void test_bright_release(void)
{
    night_engine_t e;
    long long flap_ms = failed_day(&e, 60000);
    night_inputs_t in = visible_light();
    const long long first_bright = flap_ms + 1000;
    for (long long ms = first_bright; ms < first_bright + 120000; ms += 1000) {
        assert(tick(&e, &in, ms) == NIGHT_DECIDE_NONE);
        assert(e.awb.non_ir_pct == 100 && e.day_raise_pct == 75 && e.auto_pending == 0);
    }
    puts("PASS dusk flap raises day threshold and blocks immediate return");

    long long release = first_bright + 120000;
    assert(tick(&e, &in, release) == NIGHT_DECIDE_NONE);
    assert(e.day_raise_pct == 0 && e.day_raise_bright_since_ms == 0);
    assert(e.auto_pending == 1 && e.auto_streak_s == 0);
    /* Ordinary day dwell still runs, with the existing 2x flap penalty. */
    assert(tick(&e, &in, release + 3999) == NIGHT_DECIDE_NONE);
    assert(tick(&e, &in, release + 4000) == NIGHT_DECIDE_DAY && e.state == 0);
    puts("PASS 120 s of bright visible light releases lock; day returns after dwell");
}

static void test_continuity_and_lock(void)
{
    night_engine_t e;
    long long start = failed_day(&e, 180000);
    night_inputs_t in = visible_light();
    assert(tick(&e, &in, start + 1000) == NIGHT_DECIDE_NONE);
    assert(tick(&e, &in, start + 121000) == NIGHT_DECIDE_NONE && e.day_raise_pct == 75);
    assert(tick(&e, &in, start + 180000) == NIGHT_DECIDE_NONE && e.day_raise_pct == 0);
    puts("PASS bright release waits for the post-transition lock");

    start = failed_day(&e, 60000);
    assert(tick(&e, &in, start + 1000) == NIGHT_DECIDE_NONE);
    in.hw_exp = 513;
    assert(tick(&e, &in, start + 60000) == NIGHT_DECIDE_NONE);
    assert(e.day_raise_bright_since_ms == 0);
    in.hw_exp = 512;
    assert(tick(&e, &in, start + 61000) == NIGHT_DECIDE_NONE);
    in.awb.valid = 0;
    assert(tick(&e, &in, start + 120000) == NIGHT_DECIDE_NONE);
    assert(e.day_raise_bright_since_ms == 0);
    in.awb.valid = 1;
    assert(tick(&e, &in, start + 121000) == NIGHT_DECIDE_NONE);
    assert(tick(&e, &in, start + 240999) == NIGHT_DECIDE_NONE && e.day_raise_pct == 75);
    assert(tick(&e, &in, start + 241000) == NIGHT_DECIDE_NONE && e.day_raise_pct == 0);
    puts("PASS above-2x gain or missing AWB restarts the bright timer");
}

static void test_other_releases(void)
{
    night_engine_t e;
    long long flap_ms = failed_day(&e, 60000);
    night_engine_set_state(&e, 2, 0, flap_ms + 1);
    /* No usable stats or IR, with manual night_no_ir holding the state. */
    night_inputs_t in = { .manual = 1 };
    int penalty = e.flap_penalty;
    long long calm = e.last_flap_ms + 1800000;
    assert(tick(&e, &in, calm) == NIGHT_DECIDE_NONE && e.day_raise_pct == 75);
    assert(tick(&e, &in, calm + 1) == NIGHT_DECIDE_NONE);
    assert(e.state == 2 && e.day_raise_pct == 0 && e.flap_penalty == penalty / 2);
    puts("PASS 30-minute calm clears failed-day memory without AE, AWB or IR");

    flap_ms = failed_day(&e, 60000);
    in = visible_light();
    assert(tick(&e, &in, flap_ms + 1) == NIGHT_DECIDE_NONE);
    in.awb.b9_rg_milli = e.cfg.ir_fp_rg_milli;
    in.awb.b9_bg_milli = e.cfg.ir_fp_bg_milli;
    assert(tick(&e, &in, flap_ms + 2) == NIGHT_DECIDE_NONE);
    assert(e.awb.non_ir_pct == 0 && e.day_raise_pct == 0 && e.day_raise_bright_since_ms == 0);
    puts("PASS IR-like scene still clears failed-day memory immediately");
}

/* ---- ov12: unified total gain, AE starvation, dark-room IR, manual ----- */

static void test_total_gain_math(void)
{
    assert(night_engine_total_gain(256, 256, 256) == 256);              /* 1x   */
    assert(night_engine_total_gain(8192, 256, 256) == 8192);            /* 32x  */
    assert(night_engine_total_gain(8192, 256, 768) == 24576);           /* 96x  */
    assert(night_engine_total_gain(8192, 256, 650) == 20800);           /* 81x  */
    assert(night_engine_total_gain(8192, 256, 1024) == 32768);          /* 128x */
    assert(night_engine_total_gain(5006, 256, 256) == 5006);            /* lit  */
    /* 257 * 256 * 384 / 65536 = 385.5: rounds half up. */
    assert(night_engine_total_gain(257, 256, 384) == 386);
    /* Unset or sub-unity digital gains count as 1x, never zero the product. */
    assert(night_engine_total_gain(8192, 0, 0) == 8192);
    assert(night_engine_total_gain(8192, 255, 1) == 8192);
    assert(night_engine_total_gain(0, 256, 256) == 0);
    /* No 64-bit wrap: the true product is up to 2^96. */
    assert(night_engine_total_gain(UINT32_MAX, 256, 256) == UINT32_MAX);
    assert(night_engine_total_gain(65536, 65536, 65536) == UINT32_MAX);  /* 2^32 */
    assert(night_engine_total_gain(65535, 65536, 65536) == 4294901760u);
    assert(night_engine_total_gain(UINT32_MAX, UINT32_MAX, UINT32_MAX) == UINT32_MAX);
    assert(night_engine_total_gain(0x10000000u, 0x10000000u, 256) == UINT32_MAX);
    puts("PASS total gain: 256 = 1x, 96x/128x exact, <1x clamps to 1x, saturates without wrap");
}

static night_engine_t *day_engine(night_engine_t *e)
{
    night_engine_cfg_t cfg;
    night_engine_defaults(&cfg);
    night_engine_init(e, &cfg, 0, 0);
    return e;
}

static night_inputs_t ae_in(int a_gain, int isp, int lum)
{
    return (night_inputs_t){
        .have_ae = 1, .hw_exp = a_gain, .hw_sgain = 256, .hw_isp = isp, .lum = lum,
    };
}

/* Runs ms of 1 Hz ticks; returns the first non-NONE action (or NONE). */
static night_action_t run_for(night_engine_t *e, const night_inputs_t *in,
                              long long *now, long long ms, night_decision_t *last)
{
    long long end = *now + ms;
    for (; *now < end; *now += 1000) {
        night_decision_t out;
        assert(night_engine_step(e, in, *now, &out) == 0);
        if (out.action != NIGHT_DECIDE_NONE) {
            if (last) *last = out;
            *now += 1000;
            return out.action;
        }
    }
    return NIGHT_DECIDE_NONE;
}

static void test_total_gain_policy(void)
{
    night_engine_t e;
    night_decision_t d;
    long long now;

    /* Defaults are the calibrated ones. */
    day_engine(&e);
    assert(e.cfg.total_gain_max == 32768 && e.cfg.starve_lum == 20);

    /* Lit room (2026-12-06): a_gain 61-65 % of the ceiling, lum 31-35.
     * exp_pct 55 used to fire here; the total-gain policy holds day. */
    day_engine(&e); now = 1000;
    night_inputs_t in = ae_in(5322, 256, 31);
    assert(run_for(&e, &in, &now, 600000, NULL) == NIGHT_DECIDE_NONE && e.state == 0);
    assert(e.total_gain == 5322 && e.exp_spent_pct == 65);

    /* Owner's dimmest acceptable day: 32x * 3x = 96x (SC4336) and 32x * 2.54x
     * (SC3336), lum 38-44, holds day: below 128x and not starved. */
    day_engine(&e); now = 1000;
    in = ae_in(8192, 768, 38);
    assert(run_for(&e, &in, &now, 600000, NULL) == NIGHT_DECIDE_NONE && e.state == 0);
    assert(e.total_gain == 24576 && e.auto_pending == 0);
    in = ae_in(8192, 650, 42);
    assert(run_for(&e, &in, &now, 600000, NULL) == NIGHT_DECIDE_NONE && e.state == 0);
    puts("PASS lit room and dimmed room (96x, lum 38) hold DAY for 10 min");

    /* 32x * 4x = 128x reaches total_gain_max: night after the 10 s dwell. */
    day_engine(&e); now = 1000;
    in = ae_in(8192, 1024, 38);
    assert(run_for(&e, &in, &now, 9000, NULL) == NIGHT_DECIDE_NONE);
    assert(e.auto_pending == 1);
    assert(run_for(&e, &in, &now, 3000, &d) == NIGHT_DECIDE_NIGHT);
    assert(d.with_ir == 1 && d.reason == NIGHT_REASON_TOTAL_GAIN);
    puts("PASS 128x (32x analog * 4x ISP) triggers NIGHT with reason TOTAL_GAIN");

    /* Dark room: the ISP caps its gain at 3x, so total stays 96x, but the
     * pegged analog gain cannot lift lum 5-6: starvation. */
    day_engine(&e); now = 1000;
    in = ae_in(8192, 768, 6);
    assert(run_for(&e, &in, &now, 12000, &d) == NIGHT_DECIDE_NIGHT);
    assert(d.reason == NIGHT_REASON_STARVED && e.total_gain == 24576);
    /* Boundary: lum == starve_lum starves, one above does not; an analog gain
     * one step short of the ceiling never starves. */
    day_engine(&e); now = 1000;
    in = ae_in(8192, 768, 20);
    assert(run_for(&e, &in, &now, 12000, &d) == NIGHT_DECIDE_NIGHT && d.reason == NIGHT_REASON_STARVED);
    day_engine(&e); now = 1000;
    in = ae_in(8192, 768, 21);
    assert(run_for(&e, &in, &now, 600000, NULL) == NIGHT_DECIDE_NONE);
    day_engine(&e); now = 1000;
    in = ae_in(8191, 768, 5);
    assert(run_for(&e, &in, &now, 600000, NULL) == NIGHT_DECIDE_NONE);
    /* A brief dip (person walking past) shorter than the dwell does not switch. */
    day_engine(&e); now = 1000;
    in = ae_in(8192, 768, 6);
    assert(run_for(&e, &in, &now, 8000, NULL) == NIGHT_DECIDE_NONE);
    in = ae_in(8192, 768, 38);
    assert(run_for(&e, &in, &now, 600000, NULL) == NIGHT_DECIDE_NONE && e.state == 0);
    puts("PASS starvation: pegged a_gain + lum <= 20 -> NIGHT; lum 21, a_gain 8191, short dip -> DAY");

    /* Legacy rules stay available: total_gain_max 0 restores exp_pct/ISP/SGAIN. */
    night_engine_cfg_t cfg;
    night_engine_defaults(&cfg);
    cfg.total_gain_max = 0;
    night_engine_init(&e, &cfg, 0, 0); now = 1000;
    in = ae_in(5322, 256, 31);
    assert(run_for(&e, &in, &now, 12000, &d) == NIGHT_DECIDE_NIGHT && d.reason == NIGHT_REASON_EXP);
    night_engine_init(&e, &cfg, 0, 0); now = 1000;
    in = ae_in(1000, 257, 40);
    assert(run_for(&e, &in, &now, 12000, &d) == NIGHT_DECIDE_NIGHT && d.reason == NIGHT_REASON_ISP_GAIN);
    cfg.use_relative_exp = 0;
    cfg.total_gain_max = 32768;
    night_engine_init(&e, &cfg, 0, 0); now = 1000;
    in = ae_in(5001, 256, 40);
    assert(run_for(&e, &in, &now, 12000, &d) == NIGHT_DECIDE_NIGHT && (d.reason & NIGHT_REASON_EXP));
    puts("PASS total_gain_max=0 and use_relative_exp=0 keep the legacy triggers");

    night_metrics_t m;
    day_engine(&e); now = 1000;
    in = ae_in(8192, 768, 6);
    (void)run_for(&e, &in, &now, 1000, NULL);
    night_engine_metrics(&e, now, &m);
    assert(m.night_total_gain == 24576 && m.night_lum == 6);
    in = (night_inputs_t){ 0 };
    (void)run_for(&e, &in, &now, 1000, NULL);
    night_engine_metrics(&e, now, &m);
    assert(m.night_total_gain == 0 && m.night_lum == -1);
    puts("PASS metrics report total gain and lum, 0/-1 without AE");
}

/* A synthetic AWB grid: `far_pct` of the blocks sit far_milli from the
 * fingerprint in R/G, the rest near_milli. */
static int g_rg[NIGHT_AWB_BLOCKS], g_bg[NIGHT_AWB_BLOCKS];

static night_awb_stats_t grid(int fp_rg, int fp_bg, int far_pct, int far_milli, int near_milli)
{
    int n_far = NIGHT_AWB_BLOCKS * far_pct / 100;
    for (int i = 0; i < NIGHT_AWB_BLOCKS; i++) {
        g_rg[i] = fp_rg + (i < n_far ? far_milli : near_milli);
        g_bg[i] = fp_bg;
    }
    return (night_awb_stats_t){
        .valid = 1, .b9_rg_milli = fp_rg, .b9_bg_milli = fp_bg,
        .block_rg_milli = g_rg, .block_bg_milli = g_bg, .block_count = NIGHT_AWB_BLOCKS,
    };
}

static void test_dark_room_ir_hold(void)
{
    static const struct { const char *name; int rg, bg, near_pct; } sens[] = {
        { "SC4336", 1087, 1026, 10 },   /* 0.120: 9-10 % live */
        { "SC3336", 1098, 1008, 11 },   /* 0.120: 10-11 % live */
    };
    for (unsigned s = 0; s < 2; s++) {
        night_engine_cfg_t cfg;
        night_engine_defaults(&cfg);
        cfg.ir_fp_rg_milli = sens[s].rg;
        cfg.ir_fp_bg_milli = sens[s].bg;
        cfg.colour_block_dist_milli = 120;
        night_engine_t e;
        night_engine_init(&e, &cfg, 0, 0);
        long long now = 1000;
        night_decision_t d;

        /* Dark room in day: starved -> night. */
        night_inputs_t in = ae_in(8192, 768, 6);
        assert(run_for(&e, &in, &now, 12000, &d) == NIGHT_DECIDE_NIGHT);
        /* Under IR: AE relaxes (a_gain 850-1580, lum 46-53), blocks scatter
         * around the learned fingerprint; 10-11 % lie beyond 0.120. */
        in = ae_in(1580, 256, 52);
        in.light_on = 1;
        in.awb = grid(sens[s].rg, sens[s].bg, sens[s].near_pct, 130, 40);
        assert(run_for(&e, &in, &now, 600000, NULL) == NIGHT_DECIDE_NONE);
        night_metrics_t m;
        night_engine_metrics(&e, now, &m);
        assert(e.state == 1 && m.night_colour_non_ir_pct == sens[s].near_pct);
        assert(m.night_day_raise_pct == 0 && m.night_flap_penalty == 1);
        assert(m.night_flips_1h == 1 && m.night_transitions_day_total == 0);
        /* Stock fingerprint and 0.050 on the same scene: 100 % "colour". */
        night_awb_result_t r;
        night_engine_awb_eval(&in.awb, 1011, 1053, 50, &r);
        assert(r.non_ir_pct == 100);

        /* Lit room under IR (b9 0.176/0.231 from the fingerprint): day. */
        in = ae_in(394, 256, 28);
        in.light_on = 1;
        in.awb = grid(sens[s].rg, sens[s].bg, 100, s ? 231 : 176, 0);
        assert(run_for(&e, &in, &now, 40000, &d) == NIGHT_DECIDE_DAY);
        assert(d.reason == NIGHT_REASON_COLOUR);
        printf("PASS %s dark IR room holds NIGHT 10 min at %d %% non-IR (fp %d/%d, 0.120); lit room returns DAY\n",
               sens[s].name, sens[s].near_pct, sens[s].rg, sens[s].bg);
    }
}

static void test_day_raise_needs_90(void)
{
    night_engine_t e;
    long long flap_ms = failed_day(&e, 60000);
    /* Low gain but only 80 % of the blocks coloured (a dark room under IR
     * with a stale fingerprint scored 79-86 %): must not release the lock. */
    night_inputs_t in = visible_light();
    in.awb = grid(e.cfg.ir_fp_rg_milli, e.cfg.ir_fp_bg_milli, 80, 200, 0);
    for (long long ms = flap_ms + 1000; ms < flap_ms + 400000; ms += 1000) {
        assert(tick(&e, &in, ms) == NIGHT_DECIDE_NONE);
        assert(e.awb.non_ir_pct == 80 && e.day_raise_pct == 75);
        assert(e.day_raise_bright_since_ms == 0);
    }
    in.awb = grid(e.cfg.ir_fp_rg_milli, e.cfg.ir_fp_bg_milli, 90, 200, 0);
    long long t = flap_ms + 400000;
    assert(tick(&e, &in, t) == NIGHT_DECIDE_NONE && e.day_raise_bright_since_ms == t);
    assert(tick(&e, &in, t + 120000) == NIGHT_DECIDE_NONE && e.day_raise_pct == 0);
    puts("PASS failed-day memory: 80 % non-IR keeps it, >= 90 % for 120 s releases it");
}

static void test_manual_no_flap(void)
{
    night_engine_t e;
    day_engine(&e);
    night_inputs_t man = { .manual = 1 };
    long long now = 1000;
    /* Operator test pattern: day/night/day/night inside 5 minutes. */
    for (int i = 0; i < 6; i++) {
        night_engine_set_state(&e, (i & 1) ? 0 : 1, (i & 1) ? 0 : 1, now);
        assert(tick(&e, &man, now + 500) == NIGHT_DECIDE_NONE);
        now += 20000;
    }
    night_metrics_t m;
    night_engine_metrics(&e, now, &m);
    assert(m.night_flap_penalty == 1 && m.night_flips_1h == 0 && m.night_day_raise_pct == 0);
    assert(e.flips_n == 0);
    assert(m.night_transitions_day_total == 3 && m.night_transitions_night_total == 3);
    assert(e.state == 0 && e.day_entry_ms == 0 && e.day_entry_pct == -1);

    /* Back to auto in a dark room right after a manual day: one auto night,
     * not scored as a failed auto day. */
    night_inputs_t in = ae_in(8192, 768, 6);
    now += 60000;   /* the manual switch's lock */
    night_decision_t d;
    assert(run_for(&e, &in, &now, 12000, &d) == NIGHT_DECIDE_NIGHT);
    assert(tick(&e, &in, now) == NIGHT_DECIDE_NONE);   /* flips_1h refreshes per step */
    night_engine_metrics(&e, now, &m);
    assert(m.night_flap_penalty == 1 && m.night_day_raise_pct == 0 && m.night_flips_1h == 1);
    assert(e.flips_n == 1);

    /* The real auto flap still counts: auto day, then auto night in 300 s. */
    night_engine_t f;
    long long fl = failed_day(&f, 60000);
    night_engine_metrics(&f, fl, &m);
    assert(m.night_flap_penalty == 2 && m.night_day_raise_pct == 75 && f.flips_n == 2);
    puts("PASS manual day/night x6 leaves flap_penalty 1, flips_1h 0, day_raise 0; auto flaps still count");
}

static void check_exp_payload(int hz, int fps, int line_rate, int vts, int step)
{
    g_mains_hz = hz;
    g_cfg_fps = fps;
    g_sensor_line_rate = line_rate;
    exposure[0x20 / 4] = 2;  /* tuning-file exposure minimum: must survive */
    exposure[0x3c / 4] = 1;  /* tuning-file step: must be replaced */
    assert(ae_init_isp_params() == 0);
    assert(sent_fps == fps && sent_vts == vts);
    assert(exposure[0x1c / 4] == (unsigned)(vts - SENSOR_EXP_MARGIN));
    assert(exposure[0x20 / 4] == 2 && exposure[0x3c / 4] == (unsigned)step);
}

static void check_mode(int hz, int fps, int line_rate, int vts, int step)
{
    check_exp_payload(hz, fps, line_rate, vts, step);
    /* 1296 active rows; the SC3336 also reads 1296 rows. */
    assert(vts - ENC_HEIGHT >= 37);
}

static void test_mains(void)
{
    static const struct {
        int hz, day, night, gop;
        int dvts4336, dvts3336, nvts4336, nvts3336, step4336, step3336;
    } cases[] = {
        { 60, 30, 24, 60, 1333, 1360, 1667, 1700, 333, 340 },
        { 50, 25, 25, 50, 1600, 1632, 1600, 1632, 400, 408 },
    };
    assert(MAINS_DEFAULT_HZ == 60 && ENC_FPS == 30 && ENC_GOP == 60);
    assert(NIGHT_FPS_60HZ == 24 && SENSOR_CROP_MAX_FPS == 30 && SENSOR_FULL_MAX_FPS == 25);
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int hz = cases[i].hz;
        int day = mains_startup_fps(hz, SENSOR_CROP_MAX_FPS);
        int night = video_fps_for_mode(day, 1);
        assert(mains_fps(hz) == cases[i].day && day == cases[i].day);
        assert(video_fps_for_mode(day, 0) == day && night == cases[i].night);
        assert(2 * day == cases[i].gop);
        /* Every default frame period is a whole number of mains half-cycles. */
        assert((2 * hz) % day == 0 && (2 * hz) % night == 0);
        int dv4336 = sensor_vts(SENSOR_LINE_RATE_SC4336, day);
        int dv3336 = sensor_vts(SENSOR_LINE_RATE_SC3336, day);
        int nv4336 = sensor_vts(SENSOR_LINE_RATE_SC4336, night);
        int nv3336 = sensor_vts(SENSOR_LINE_RATE_SC3336, night);
        int s4336 = mains_exp_step(SENSOR_LINE_RATE_SC4336, hz);
        int s3336 = mains_exp_step(SENSOR_LINE_RATE_SC3336, hz);
        assert(dv4336 == cases[i].dvts4336 && dv3336 == cases[i].dvts3336);
        assert(nv4336 == cases[i].nvts4336 && nv3336 == cases[i].nvts3336);
        assert(s4336 == cases[i].step4336 && s3336 == cases[i].step3336);
        check_mode(hz, day, SENSOR_LINE_RATE_SC4336, dv4336, s4336);
        check_mode(hz, day, SENSOR_LINE_RATE_SC3336, dv3336, s3336);
        check_mode(hz, night, SENSOR_LINE_RATE_SC4336, nv4336, s4336);
        check_mode(hz, night, SENSOR_LINE_RATE_SC3336, nv3336, s3336);
        printf("PASS %d Hz: %d/%d fps day/night, GOP %d, VTS day %d/%d night %d/%d, "
               "exp_step %d/%d (SC4336/SC3336)\n",
               hz, day, night, 2 * day, dv4336, dv3336, nv4336, nv3336, s4336, s3336);
    }

    /* sensor_sc4336 full_res=1 (25 fps max): 60 Hz clamps to 24, never 25. */
    assert(mains_startup_fps(60, SENSOR_FULL_MAX_FPS) == 24);
    assert(video_fps_for_mode(24, 0) == 24 && video_fps_for_mode(24, 1) == 24);
    assert(mains_startup_fps(50, SENSOR_FULL_MAX_FPS) == 25);
    assert(mains_startup_fps(60, 20) == 20 && mains_startup_fps(50, 20) == 20);
    int v = sensor_vts(SENSOR_LINE_RATE_SC4336, 24);
    assert(v == 1667 && v - SC4336_FULL_HEIGHT == 227);
    puts("PASS full_res=1 (max 25 fps): 60 Hz clamps to 24/24 fps GOP 48 VTS 1667, 50 Hz stays 25");

    assert(video_fps_for_mode(30, 0) == 30 && video_fps_for_mode(30, 1) == 24);
    assert(video_fps_for_mode(26, 1) == 24 && video_fps_for_mode(25, 1) == 25);
    assert(video_fps_for_mode(20, 0) == 20 && video_fps_for_mode(20, 1) == 20);
    puts("PASS CLI override policy: above 25 uses 24 at night; 25 and lower stay unified");
}

int main(void)
{
    test_bright_release();
    test_continuity_and_lock();
    test_other_releases();
    test_total_gain_math();
    test_total_gain_policy();
    test_dark_room_ir_hold();
    test_day_raise_needs_90();
    test_manual_no_flap();
    test_mains();
    return 0;
}
