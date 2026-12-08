/* night_engine.c — pure-C night-vision policy engine (stage 6d + 7b, Phase C).
 * No hardware, no threads, no libm, no allocation. See night_engine.h.
 *
 * HARD RULE: there is no lamp-down probe anywhere in this file and no code
 * path can ask for the IR LEDs to be turned off to measure light. Day is
 * decided from colour (AWB blocks), the sun, the clock, an external sensor or
 * a manual command. Automatic IR LED on/off switching is expressed only
 * through night_decision_t.with_ir.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "night_engine.h"

#define PI_D          3.14159265358979323846
#define DEG2RAD(d)    ((d) * (PI_D / 180.0))
#define RAD2DEG(r)    ((r) * (180.0 / PI_D))

/* =========================================================================
 * 1. Small double math (no libm: identical results on ARM musl and x86 gcc)
 * ========================================================================= */

static double ne_reduce(double x, double period)
{
    double k = x / period;
    /* round-half-away-from-zero without floor()/round() */
    double kr = (k >= 0.0) ? (double)(long long)(k + 0.5)
                           : (double)(long long)(k - 0.5);
    return x - kr * period;
}

static double ne_sin(double x)
{
    x = ne_reduce(x, 2.0 * PI_D);            /* [-pi, pi] */
    if (x >  PI_D / 2.0) x =  PI_D - x;      /* fold to [-pi/2, pi/2] */
    if (x < -PI_D / 2.0) x = -PI_D - x;
    double x2 = x * x;
    /* Taylor to x^15: |error| < 1e-14 on [-pi/2, pi/2] */
    double t = x;
    double s = x;
    static const double f[] = { 6.0, 20.0, 42.0, 72.0, 110.0, 156.0, 210.0 };
    for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
        t = -t * x2 / f[i];
        s += t;
    }
    return s;
}

static double ne_cos(double x)
{
    return ne_sin(x + PI_D / 2.0);
}

static double ne_sqrt(double x)
{
    if (x <= 0.0) return 0.0;
    double g = (x > 1.0) ? x : 1.0;
    for (int i = 0; i < 40; i++) {
        double ng = 0.5 * (g + x / g);
        if (ng == g) break;
        g = ng;
    }
    return g;
}

static double ne_atan(double x)
{
    /* atan(x) = 2*atan(x / (1 + sqrt(1+x^2))), applied twice, then Taylor. */
    int neg = (x < 0.0);
    if (neg) x = -x;
    double t = x / (1.0 + ne_sqrt(1.0 + x * x));
    t = t / (1.0 + ne_sqrt(1.0 + t * t));
    /* |t| <= tan(pi/16) ~= 0.199 after two reductions */
    double t2 = t * t;
    double term = t;
    double sum = t;
    for (int n = 1; n < 12; n++) {
        term *= -t2;
        sum += term / (double)(2 * n + 1);
    }
    double r = 4.0 * sum;
    return neg ? -r : r;
}

static double ne_asin(double y)
{
    if (y >=  1.0) return  PI_D / 2.0;
    if (y <= -1.0) return -PI_D / 2.0;
    return ne_atan(y / ne_sqrt(1.0 - y * y));
}

static double ne_acos(double y)
{
    return PI_D / 2.0 - ne_asin(y);
}

/* =========================================================================
 * 2. Integer helpers
 * ========================================================================= */

int night_engine_isqrt(int64_t x)
{
    if (x <= 0) return 0;
    uint64_t v = (uint64_t)x;
    uint64_t rem = 0, root = 0;
    for (int i = 0; i < 32; i++) {
        root <<= 1;
        rem = (rem << 2) | (v >> 62);
        v <<= 2;
        if (root < rem) {
            rem -= root + 1;
            root += 2;
        }
    }
    return (int)(root >> 1);
}

uint32_t night_engine_total_gain(uint32_t a_gain, uint32_t d_gain, uint32_t isp_d_gain)
{
    /* A zero or sub-unity digital gain is an unset field, not a real
     * attenuation: letting it through would zero the product and hide a
     * pegged analog gain from the night trigger. */
    if (d_gain < NIGHT_GAIN_UNITY)     d_gain = NIGHT_GAIN_UNITY;
    if (isp_d_gain < NIGHT_GAIN_UNITY) isp_d_gain = NIGHT_GAIN_UNITY;
    /* Up to 2^96 before the shift: split it so nothing wraps in 64 bits. */
    uint64_t ad = (uint64_t)a_gain * d_gain;                 /* < 2^64 */
    uint64_t hi = (ad >> 32) * isp_d_gain;                   /* < 2^64 */
    uint64_t lo = (ad & 0xffffffffULL) * isp_d_gain;         /* < 2^64 */
    if (hi >> 16)                        /* product >= 2^48: result >= 2^32 */
        return UINT32_MAX;
    uint64_t sum = (hi << 32) + lo;
    if (sum < lo)                                            /* carry: >= 2^64 */
        return UINT32_MAX;
    uint64_t r = (sum >> 16) + ((sum >> 15) & 1);            /* round half up */
    return r > UINT32_MAX ? UINT32_MAX : (uint32_t)r;
}

static int clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int imin(int a, int b) { return a < b ? a : b; }

/* =========================================================================
 * 3. Civil date from a Unix timestamp (Howard Hinnant's algorithm)
 * ========================================================================= */

static int ne_is_leap(int y)
{
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

static const int ne_mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

static void ne_civil_from_days(int64_t z, int *yy, int *mm, int *dd)
{
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y   = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp  = (5 * doy + 2) / 153;
    unsigned d   = doy - (153 * mp + 2) / 5 + 1;
    unsigned m   = mp < 10 ? mp + 3 : mp - 9;
    *yy = (int)(y + (m <= 2));
    *mm = (int)m;
    *dd = (int)d;
}

static int ne_day_of_year(int64_t utc_sec)
{
    if (utc_sec < 0) return 1;
    int64_t days = utc_sec / 86400;
    int y, m, d;
    ne_civil_from_days(days, &y, &m, &d);
    int doy = d;
    for (int i = 0; i < m - 1; i++) doy += ne_mdays[i];
    if (m > 2 && ne_is_leap(y)) doy += 1;
    return doy;
}

/* =========================================================================
 * 4. Solar geometry (NOAA low-precision / Spencer equations)
 * ========================================================================= */

typedef struct {
    double decl;        /* radians */
    double eqtime;      /* minutes */
    int    doy;
    double hours;       /* UTC hours of day */
} ne_solar_t;

static void ne_solar_terms(long long utc_sec, ne_solar_t *s)
{
    s->doy   = ne_day_of_year(utc_sec);
    s->hours = (double)(utc_sec % 86400) / 3600.0;
    double gamma = (2.0 * PI_D / 365.0) * ((double)s->doy - 1.0 + (s->hours - 12.0) / 24.0);
    double g2 = 2.0 * gamma, g3 = 3.0 * gamma;
    s->decl = 0.006918
            - 0.399912 * ne_cos(gamma) + 0.070257 * ne_sin(gamma)
            - 0.006758 * ne_cos(g2)    + 0.000907 * ne_sin(g2)
            - 0.002697 * ne_cos(g3)    + 0.001480 * ne_sin(g3);
    s->eqtime = 229.18 * (0.000075
            + 0.001868 * ne_cos(gamma) - 0.032077 * ne_sin(gamma)
            - 0.014615 * ne_cos(g2)    - 0.040849 * ne_sin(g2));
}

int night_engine_solar_elevation_mdeg(long long utc_sec, int lat_mdeg, int lon_mdeg)
{
    if (utc_sec < NIGHT_UTC_VALID_MIN) return 0;
    ne_solar_t s;
    ne_solar_terms(utc_sec, &s);
    double lat = DEG2RAD((double)lat_mdeg / 1000.0);
    double lon = (double)lon_mdeg / 1000.0;
    double tst = s.hours * 60.0 + s.eqtime + 4.0 * lon;
    double ha  = DEG2RAD(tst / 4.0 - 180.0);
    double se  = ne_sin(lat) * ne_sin(s.decl)
               + ne_cos(lat) * ne_cos(s.decl) * ne_cos(ha);
    double el  = RAD2DEG(ne_asin(se));
    return (int)(el * 1000.0 + (el >= 0.0 ? 0.5 : -0.5));
}

/* Dawn/dusk as local minutes of day for an elevation angle. Returns 0 on
 * success, -1 when the sun never crosses that angle today (polar day/night)
 * or the inputs are unusable. */
static int ne_solar_events_min(long long utc_sec, int lat_mdeg, int lon_mdeg,
                               int angle_mdeg, int tz_off_min,
                               int *dawn_min, int *dusk_min)
{
    if (utc_sec < NIGHT_UTC_VALID_MIN) return -1;
    if (lat_mdeg == 0 && lon_mdeg == 0) return -1;
    ne_solar_t s;
    ne_solar_terms(utc_sec, &s);
    double lat = DEG2RAD((double)lat_mdeg / 1000.0);
    double lon = (double)lon_mdeg / 1000.0;
    double sl  = ne_sin(lat), cl = ne_cos(lat);
    double sd  = ne_sin(s.decl), cd = ne_cos(s.decl);
    double sa  = ne_sin(DEG2RAD((double)angle_mdeg / 1000.0));
    double denom = cl * cd;
    if (denom > -1e-9 && denom < 1e-9) return -1;      /* poles */
    double cosH0 = (sa - sl * sd) / denom;
    if (cosH0 > 1.0 || cosH0 < -1.0) return -1;        /* no crossing today */
    double h0 = RAD2DEG(ne_acos(cosH0));
    double rise_utc = 720.0 - 4.0 * (lon + h0) - s.eqtime;
    double set_utc  = 720.0 - 4.0 * (lon - h0) - s.eqtime;
    double rise_loc = rise_utc + (double)tz_off_min;
    double set_loc  = set_utc  + (double)tz_off_min;
    while (rise_loc <    0.0) rise_loc += 1440.0;
    while (rise_loc >= 1440.0) rise_loc -= 1440.0;
    while (set_loc  <    0.0) set_loc  += 1440.0;
    while (set_loc  >= 1440.0) set_loc  -= 1440.0;
    *dawn_min = (int)(rise_loc + 0.5);
    *dusk_min = (int)(set_loc  + 0.5);
    return 0;
}

/* Shortest signed distance between two minutes of day (a-b in [-720,720]). */
static int min_day_dist(int a, int b)
{
    int d = (a - b) % 1440;
    if (d >  720) d -= 1440;
    if (d < -720) d += 1440;
    return d;
}

static int min_in_range_wrap(int m, int from, int to)
{
    if (from == to) return 0;
    if (from < to)  return (m >= from && m < to);
    return (m >= from || m < to);
}

/* =========================================================================
 * 5. Defaults / clamp / lifecycle
 * ========================================================================= */

void night_engine_defaults(night_engine_cfg_t *c)
{
    memset(c, 0, sizeof(*c));

    c->switch_by               = NIGHT_SWITCH_PICTURE;
    c->day_source              = NIGHT_DAY_SOURCE_COLOR;
    c->colour_day_pct          = 35;
    c->colour_block_dist_milli = 50;
    c->ir_fp_rg_milli          = 1011;   /* WS03 measured IR-only baseline */
    c->ir_fp_bg_milli          = 1053;

    c->exp_pct                 = 55;
    c->use_relative_exp        = 1;
    c->trigger_hw_exp          = 5000;   /* legacy behaviour kept intact */
    c->day_hw_exp              = 2500;
    c->ae_ceiling              = 8192;
    /* 2026-12-06 dark-room calibration, both sensors: the DAY AE pegs at
     * a_gain 8192 and IspDGain 768 = 24576 (96x) in a dimmed room (lum 38-44)
     * AND in a dark room (lum 5-6), so total gain cannot tell them apart; 128x
     * sits 33 % above that ceiling and only fires on a conf that adds more
     * digital gain. The luma does separate them, hence the starvation rule. */
    c->total_gain_max          = 32768;
    c->starve_lum              = 20;

    c->auto_night_delay_s      = 10;
    c->auto_day_delay_s        = 30;
    c->confirm_samples         = 10;
    c->confirm_tick_ms         = 100;
    c->use_confirm_samples     = 0;
    c->lock_ms                 = 60000;
    c->transition_delay_ms     = 500;
    c->monitor_delay_s         = 1;

    c->night_from_min          = 20 * 60;
    c->day_from_min            = 7 * 60;
    c->window_minutes          = 30;
    c->lat_mdeg                = 0;
    c->lon_mdeg                = 0;
    c->sun_night_angle_mdeg    = -6000;
    c->sun_day_angle_mdeg      = -4000;

    c->sensor_gpio             = -1;
    c->sensor_invert           = 0;
    c->adc_channel             = 0;
    c->min_threshold           = 500;
    c->max_threshold           = 2000;

    c->color_to_gray           = 0;
    c->fail_safe               = NIGHT_FAIL_SAFE_NIGHT;
    c->enabled                 = 1;
}

void night_engine_clamp(night_engine_cfg_t *c)
{
    c->switch_by = clamp_int(c->switch_by, 0, NIGHT_SWITCH_PICTURE_NEAR_CLOCK);
    c->day_source = clamp_int(c->day_source, 0, NIGHT_DAY_SOURCE_EXP);
    c->colour_day_pct = clamp_int(c->colour_day_pct, 0, 100);
    c->colour_block_dist_milli = clamp_int(c->colour_block_dist_milli, 0, 1000);
    c->ir_fp_rg_milli = clamp_int(c->ir_fp_rg_milli, 1, 4000);
    c->ir_fp_bg_milli = clamp_int(c->ir_fp_bg_milli, 1, 4000);
    c->exp_pct = clamp_int(c->exp_pct, 1, 100);
    c->use_relative_exp = c->use_relative_exp ? 1 : 0;
    c->ae_ceiling = (uint32_t)clamp_int((int)c->ae_ceiling, 1, 1000000);
    if (c->total_gain_max > NIGHT_TOTAL_GAIN_LIMIT)
        c->total_gain_max = NIGHT_TOTAL_GAIN_LIMIT;
    c->starve_lum = clamp_int(c->starve_lum, 0, 255);
    c->auto_night_delay_s = clamp_int(c->auto_night_delay_s, 0, 86400);
    c->auto_day_delay_s   = clamp_int(c->auto_day_delay_s, 0, 86400);
    c->confirm_samples    = clamp_int(c->confirm_samples, 0, 3600);
    c->confirm_tick_ms    = clamp_int(c->confirm_tick_ms, 10, 1000);
    c->use_confirm_samples = c->use_confirm_samples ? 1 : 0;
    c->lock_ms            = clamp_int(c->lock_ms, 0, 3600000);
    c->transition_delay_ms = clamp_int(c->transition_delay_ms, 0, 5000);
    c->monitor_delay_s    = clamp_int(c->monitor_delay_s, 1, 3600);
    c->night_from_min     = clamp_int(c->night_from_min, 0, 1439);
    c->day_from_min       = clamp_int(c->day_from_min, 0, 1439);
    c->window_minutes     = clamp_int(c->window_minutes, 0, 720);
    c->lat_mdeg           = clamp_int(c->lat_mdeg, -90000, 90000);
    c->lon_mdeg           = clamp_int(c->lon_mdeg, -180000, 180000);
    c->sun_night_angle_mdeg = clamp_int(c->sun_night_angle_mdeg, -90000, 90000);
    c->sun_day_angle_mdeg   = clamp_int(c->sun_day_angle_mdeg, -90000, 90000);
    c->sensor_gpio        = clamp_int(c->sensor_gpio, -1, 255);
    c->sensor_invert      = c->sensor_invert ? 1 : 0;
    c->adc_channel        = clamp_int(c->adc_channel, 0, 2);
    c->min_threshold      = clamp_int(c->min_threshold, 0, 65535);
    c->max_threshold      = clamp_int(c->max_threshold, 0, 65535);
    if (c->max_threshold < c->min_threshold)
        c->max_threshold = c->min_threshold;
    c->color_to_gray      = c->color_to_gray ? 1 : 0;
    c->fail_safe          = (c->fail_safe == NIGHT_FAIL_SAFE_DAY)
                            ? NIGHT_FAIL_SAFE_DAY : NIGHT_FAIL_SAFE_NIGHT;
    c->enabled            = c->enabled ? 1 : 0;
}

void night_engine_init(night_engine_t *e, const night_engine_cfg_t *cfg,
                       long long now_ms, int initial_state)
{
    memset(e, 0, sizeof(*e));
    e->cfg = *cfg;
    night_engine_clamp(&e->cfg);
    e->state              = clamp_int(initial_state, 0, 2);
    e->cand               = -1;
    e->flap_penalty       = 1;
    e->flap_window_ms     = 300000LL;
    e->last_step_ms       = now_ms;
    e->cand_since_ms      = now_ms;
    e->last_transition_ms = 0;
    e->day_entry_ms       = 0;
    e->learned_at_ms      = 0;
    e->window_closed      = -1;   /* not applicable until a window source runs */
    e->lum                = -1;
    e->day_entry_pct      = -1;
}

int night_engine_set_cfg(night_engine_t *e, const night_engine_cfg_t *cfg)
{
    e->cfg = *cfg;
    night_engine_clamp(&e->cfg);
    return 0;
}

void night_engine_set_state(night_engine_t *e, int state, int light_on, long long now_ms)
{
    int st = clamp_int(state, 0, 2);
    if (st != e->state) {
        e->day_raise_bright_since_ms = 0;
        if (st == 0) e->transitions_day_total++;
        else         e->transitions_night_total++;
        /* An operator's switch says nothing about the automatic policy: on
         * 2026-12-06 a few manual day/night tests left flap_penalty at 8 (a
         * 240 s day dwell) and day_raise_pct at 75. So a manual switch never
         * feeds the flip ring or the flap penalty, and it clears the auto
         * day-entry stamp so the next auto night is not scored as a failed
         * auto day. */
        e->day_entry_ms = 0;
        e->day_entry_pct = -1;
        e->last_transition_ms = now_ms;
        e->lock_until_ms = now_ms + e->cfg.lock_ms;
    }
    e->state = st;
    e->light_on = light_on ? 1 : 0;
    e->cand = -1;
    e->cand_since_ms = now_ms;
    e->auto_pending = 0;
    e->auto_streak_s = 0;
}

/* =========================================================================
 * 6. AWB colour evaluation
 * ========================================================================= */

void night_engine_awb_eval(const night_awb_stats_t *s,
                           int ir_fp_rg_milli, int ir_fp_bg_milli,
                           int block_dist_milli, night_awb_result_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s || !s->valid) return;

    out->valid    = 1;
    out->rg_milli = s->b9_rg_milli;
    out->bg_milli = s->b9_bg_milli;

    int64_t drg = (int64_t)s->b9_rg_milli - (int64_t)ir_fp_rg_milli;
    int64_t dbg = (int64_t)s->b9_bg_milli - (int64_t)ir_fp_bg_milli;
    out->dist_milli = night_engine_isqrt(drg * drg + dbg * dbg);

    int64_t thresh  = (int64_t)block_dist_milli;
    int64_t thresh2 = thresh * thresh;

    int valid_blocks = 0, non_ir = 0;
    int n_blocks = s->block_count;
    if (n_blocks > NIGHT_AWB_BLOCKS) n_blocks = NIGHT_AWB_BLOCKS;
    if (s->block_rg_milli && s->block_bg_milli && n_blocks > 0) {
        for (int i = 0; i < n_blocks; i++) {
            int rg = s->block_rg_milli[i];
            int bg = s->block_bg_milli[i];
            if (rg == NIGHT_BLOCK_INVALID || bg == NIGHT_BLOCK_INVALID) continue;
            if (rg <= 0 || bg <= 0) continue;
            valid_blocks++;
            int64_t a = (int64_t)rg - (int64_t)ir_fp_rg_milli;
            int64_t b = (int64_t)bg - (int64_t)ir_fp_bg_milli;
            if (a * a + b * b > thresh2) non_ir++;
        }
    }

    out->blocks_valid   = valid_blocks;
    out->blocks_non_ir  = non_ir;
    if (valid_blocks > 0) {
        out->non_ir_pct = (int)(((int64_t)non_ir * 100 + valid_blocks / 2) / valid_blocks);
    } else {
        /* No grid: fall back to the bin-9 distance as a 0/100 signal. */
        out->non_ir_pct    = (out->dist_milli > block_dist_milli) ? 100 : 0;
        out->blocks_valid  = 1;
        out->blocks_non_ir = out->non_ir_pct / 100;
    }
}

/* =========================================================================
 * 7. Learn IR fingerprint
 * ========================================================================= */

int night_engine_learn_active(const night_engine_t *e) { return e->learn_active; }
int night_engine_learn_count(const night_engine_t *e)  { return e->learn_n; }

int night_engine_learn_fp_begin(night_engine_t *e)
{
    /* Only meaningful in night with the illuminator on: that is the state
     * whose colour signature we are learning. Never forces a state change. */
    if (e->state == 0 || !e->light_on) return -1;
    e->learn_active = 1;
    e->learn_n = 0;
    e->learn_rg_sum = 0;
    e->learn_bg_sum = 0;
    return 0;
}

int night_engine_learn_fp_sample(night_engine_t *e, const night_awb_stats_t *awb,
                                 long long now_ms)
{
    if (!e->learn_active) return -1;
    if (e->state == 0 || !e->light_on) return -1;
    if (!awb || !awb->valid) return -1;
    if (awb->b9_rg_milli <= 0 || awb->b9_bg_milli <= 0) return -1;

    e->learn_rg_sum += awb->b9_rg_milli;
    e->learn_bg_sum += awb->b9_bg_milli;
    e->learn_n++;
    if (e->learn_n >= NIGHT_LEARN_SAMPLES)
        (void)night_engine_learn_fp_finish(e, now_ms, NULL, NULL);
    return 0;
}

int night_engine_learn_fp_finish(night_engine_t *e, long long now_ms,
                                 int *rg_milli, int *bg_milli)
{
    if (!e->learn_active || e->learn_n <= 0) {
        e->learn_active = 0;
        return -1;
    }
    e->cfg.ir_fp_rg_milli = (int)((e->learn_rg_sum + e->learn_n / 2) / e->learn_n);
    e->cfg.ir_fp_bg_milli = (int)((e->learn_bg_sum + e->learn_n / 2) / e->learn_n);
    night_engine_clamp(&e->cfg);
    e->learned_at_ms = now_ms;
    if (rg_milli) *rg_milli = e->cfg.ir_fp_rg_milli;
    if (bg_milli) *bg_milli = e->cfg.ir_fp_bg_milli;
    e->learn_active = 0;
    return 0;
}

/* =========================================================================
 * 8. Candidate direction per source
 * ========================================================================= */

static int eff_exp_spent_pct(const night_engine_t *e, const night_inputs_t *in)
{
    if (!in->have_ae || in->hw_exp <= 0 || e->cfg.ae_ceiling == 0) return 0;
    int64_t pct = ((int64_t)in->hw_exp * 100 + (int64_t)e->cfg.ae_ceiling / 2)
                / (int64_t)e->cfg.ae_ceiling;
    return clamp_int((int)pct, 0, 100);
}

static int eff_night_dwell_s(const night_engine_cfg_t *c)
{
    if (c->use_confirm_samples)
        return (c->confirm_samples * c->confirm_tick_ms + 999) / 1000;
    return c->auto_night_delay_s;
}

static int eff_day_dwell_s(const night_engine_cfg_t *c)
{
    if (c->use_confirm_samples)
        return (c->confirm_samples * c->confirm_tick_ms + 999) / 1000;
    return c->auto_day_delay_s;
}

/* Picture: is it dark enough to want night? -1 = no data. */
static int picture_wants_night(const night_engine_t *e, const night_inputs_t *in,
                               int *reason)
{
    if (!in->have_ae) return -1;
    int night = 0;
    if (e->cfg.use_relative_exp && e->cfg.total_gain_max > 0) {
        /* One continuous measure replaces the three hair-triggers below: in a
         * lit room (2026-12-06) the AE parks a_gain at 55-65 % of the ceiling,
         * which tripped exp_pct 55, and a dimmed but usable room adds ISP gain
         * (IspDGain 650-768), which tripped hw_isp > 256 on the first step. */
        if (e->total_gain >= e->cfg.total_gain_max) {
            night = 1;
            *reason |= NIGHT_REASON_TOTAL_GAIN;
        }
        /* The ISP caps its own digital gain (768 on both WS03 sensors), so a
         * dark room can sit below total_gain_max for ever. A pegged analog
         * gain that still cannot lift the luma is starved: that is night. */
        if (in->hw_exp > 0 && (uint32_t)in->hw_exp >= e->cfg.ae_ceiling &&
            in->lum >= 0 && in->lum <= e->cfg.starve_lum) {
            night = 1;
            *reason |= NIGHT_REASON_STARVED;
        }
        return night;
    }
    if (e->cfg.use_relative_exp) {
        if (e->exp_spent_pct >= e->cfg.exp_pct) { night = 1; *reason |= NIGHT_REASON_EXP; }
    } else if (e->cfg.trigger_hw_exp > 0 &&
               (uint32_t)in->hw_exp > e->cfg.trigger_hw_exp) {
        night = 1;
        *reason |= NIGHT_REASON_EXP;
    }
    if (in->hw_isp > 256) { night = 1; *reason |= NIGHT_REASON_ISP_GAIN; }
    if (e->exp_spent_pct + 10 >= e->cfg.exp_pct && in->hw_sgain > 256) {
        night = 1;
        *reason |= NIGHT_REASON_SGAIN;
    }
    return night;
}

/* Picture: is it light enough to want day? -1 = the configured source cannot
 * answer (colour statistics missing). */
static int picture_wants_day(const night_engine_t *e, const night_inputs_t *in,
                             int *reason)
{
    int colour_ok = e->awb.valid &&
                    (e->awb.non_ir_pct >= imin(100, e->cfg.colour_day_pct + e->day_raise_pct)) &&
                    (e->day_raise_pct == 0 || e->awb.non_ir_pct < 100 ||
                     e->cfg.colour_day_pct + e->day_raise_pct < 100);
    int exp_ok    = (e->cfg.day_hw_exp > 0 && in->have_ae && in->hw_exp > 0 &&
                     (uint32_t)in->hw_exp < e->cfg.day_hw_exp);

    switch (e->cfg.day_source) {
    case NIGHT_DAY_SOURCE_EXP:
        if (exp_ok) *reason |= NIGHT_REASON_EXP_DAY;
        return exp_ok ? 1 : 0;
    case NIGHT_DAY_SOURCE_COLOR_OR_EXP:
        if (colour_ok) *reason |= NIGHT_REASON_COLOUR;
        if (exp_ok)    *reason |= NIGHT_REASON_EXP_DAY;
        if (colour_ok || exp_ok) return 1;
        return in->have_ae ? 0 : -1;
    case NIGHT_DAY_SOURCE_COLOR:
    default:
        if (!e->awb.valid) return -1;
        if (colour_ok) *reason |= NIGHT_REASON_COLOUR;
        return colour_ok ? 1 : 0;
    }
}

/* Near-window check for picture_near_sun / picture_near_clock.
 * Returns 1 = window closed (day requests refused), 0 = open, -1 = fail-safe. */
static int near_window_state(night_engine_t *e, const night_inputs_t *in,
                             int want_sun, int tz_off_min)
{
    if (in->utc_sec < NIGHT_UTC_VALID_MIN) return -1;

    int dawn, dusk;
    if (want_sun) {
        if (e->cfg.lat_mdeg == 0 && e->cfg.lon_mdeg == 0) return -1;
        if (ne_solar_events_min(in->utc_sec, e->cfg.lat_mdeg, e->cfg.lon_mdeg,
                                e->cfg.sun_night_angle_mdeg, tz_off_min,
                                &dawn, &dusk) != 0)
            return 1;   /* no crossing today: never let the picture bring day */
    } else {
        dawn = e->cfg.day_from_min;
        dusk = e->cfg.night_from_min;
    }

    int w  = e->cfg.window_minutes;
    int ad = min_day_dist(in->local_min, dawn); if (ad < 0) ad = -ad;
    int ae = min_day_dist(in->local_min, dusk); if (ae < 0) ae = -ae;
    return (ad <= w || ae <= w) ? 0 : 1;
}

/* =========================================================================
 * 9. Step
 * ========================================================================= */

#define FLAP_CALM_MS  1800000LL
#define DAY_RAISE_BRIGHT_MS 120000LL
#define DAY_RAISE_BRIGHT_PCT 90

static void day_raise_update(night_engine_t *e, const night_inputs_t *in,
                             long long now_ms)
{
    if (e->day_raise_pct <= 0 || e->state == 0) {
        e->day_raise_bright_since_ms = 0;
        return;
    }

    int ir_scene = e->awb.valid && e->awb.non_ir_pct < e->cfg.colour_day_pct;
    int calm = e->last_flap_ms > 0 && now_ms - e->last_flap_ms > FLAP_CALM_MS;
    /* A dark room lit only by the IR lamps also has low gain, and with a
     * stale fingerprint it scored 79-86 % non-IR (2026-12-06 dark-room run,
     * stock fingerprint): only a clearly coloured scene may bypass the lock. */
    int bright = in->have_ae && in->hw_exp > 0 && in->hw_exp <= 512 &&
                 e->awb.valid && e->awb.non_ir_pct >= DAY_RAISE_BRIGHT_PCT;
    if (!bright)
        e->day_raise_bright_since_ms = 0;
    else if (!e->day_raise_bright_since_ms)
        e->day_raise_bright_since_ms = now_ms;

    /* A different IR-like scene, a calm half hour, or sustained visible
     * light at low analog gain all let the normal day threshold work again. */
    if (ir_scene || calm ||
        (bright && now_ms >= e->lock_until_ms &&
         now_ms - e->day_raise_bright_since_ms >= DAY_RAISE_BRIGHT_MS)) {
        e->day_raise_pct = 0;
        e->day_raise_bright_since_ms = 0;
        if (e->cand == 0)
            e->cand = -1;  /* start the normal day dwell with the new threshold */
    }
}

static void flips_update(night_engine_t *e, long long now_ms)
{
    int n = 0;
    for (int i = 0; i < e->flips_n; i++) {
        long long ts = e->flips_ring[i];
        if (ts > 0 && now_ms - ts <= 3600000LL) n++;
    }
    e->flips_1h = n;

    /* Penalty halves after 1800 s without flapping, one step at a time. */
    if (e->flap_penalty > 1 && e->last_flap_ms > 0 &&
        now_ms - e->last_flap_ms > FLAP_CALM_MS) {
        e->flap_penalty /= 2;
        e->last_flap_ms = (e->flap_penalty > 1) ? now_ms : 0;
    }
}

static void commit_decision(night_engine_t *e, long long now_ms,
                            int to_state, int reason)
{
    if (to_state != 0 && e->state == 1) {
        /* IR restore inside night (lamp found off): not a day/night flip, so
         * it must not feed the flip ring, the totals or the flap penalty. */
        e->light_on = 1;
        e->lock_until_ms = now_ms + e->cfg.lock_ms;
        e->cand = -1;
        e->cand_since_ms = now_ms;
        e->auto_pending = 0;
        e->auto_streak_s = 0;
        return;
    }
    if (to_state == 0) {
        e->transitions_day_total++;
        e->day_entry_ms = now_ms;
        e->day_entry_pct = e->awb.valid ? e->awb.non_ir_pct : -1;
        e->probe_verdict = (reason & NIGHT_REASON_COLOUR)
                           ? NIGHT_VERDICT_DAY_COLOUR : NIGHT_VERDICT_STILL_IR;
    } else {
        e->transitions_night_total++;
        if (e->day_entry_ms > 0 &&
            now_ms - e->day_entry_ms <= e->flap_window_ms) {
            e->flap_penalty = imin(e->flap_penalty * 2, 8);
            e->last_flap_ms = now_ms;
            if ((reason & NIGHT_REASON_DARK_MASK) && e->day_entry_pct >= 0) {
                int need = e->day_entry_pct + 10 - e->cfg.colour_day_pct;
                if (need > e->day_raise_pct) e->day_raise_pct = imin(need, 100);
            }
        }
        e->probe_verdict = NIGHT_VERDICT_STILL_IR;
    }
    e->flips_ring[e->flips_head] = now_ms;
    e->flips_head = (e->flips_head + 1) % NIGHT_FLIP_RING;
    if (e->flips_n < NIGHT_FLIP_RING) e->flips_n++;

    e->state = to_state;
    e->day_raise_bright_since_ms = 0;
    e->light_on = (to_state != 0);
    e->last_transition_ms = now_ms;
    e->lock_until_ms = now_ms + e->cfg.lock_ms;
    e->cand = -1;
    e->cand_since_ms = now_ms;
    e->auto_pending = 0;
    e->auto_streak_s = 0;
}

static void learn_tick(night_engine_t *e, const night_inputs_t *in, long long now_ms)
{
    if (!e->learn_active) return;
    (void)night_engine_learn_fp_sample(e, &in->awb, now_ms);
}

static void note_failsafe(night_engine_t *e)
{
    if (!e->failsafe_active) {
        e->failsafe_total++;
        e->failsafe_active = 1;
    }
}

int night_engine_step(night_engine_t *e, const night_inputs_t *in,
                      long long now_ms, night_decision_t *out)
{
    memset(out, 0, sizeof(*out));
    out->action = NIGHT_DECIDE_NONE;

    if (now_ms < e->last_step_ms) e->day_raise_bright_since_ms = 0;
    e->last_step_ms = now_ms;
    e->light_on = in->light_on ? 1 : 0;

    e->exp_spent_pct = eff_exp_spent_pct(e, in);
    if (in->have_ae && in->hw_exp > 0) {
        e->total_gain = night_engine_total_gain((uint32_t)in->hw_exp,
                                                (uint32_t)(in->hw_sgain > 0 ? in->hw_sgain : 0),
                                                (uint32_t)(in->hw_isp > 0 ? in->hw_isp : 0));
        e->lum = in->lum;
    } else {
        e->total_gain = 0;
        e->lum = -1;
    }
    e->sun_elev_mdeg = (in->utc_sec >= NIGHT_UTC_VALID_MIN)
                       ? night_engine_solar_elevation_mdeg(in->utc_sec,
                                                           e->cfg.lat_mdeg,
                                                           e->cfg.lon_mdeg)
                       : 0;

    e->awb.valid = 0;
    if (in->awb.valid)
        night_engine_awb_eval(&in->awb, e->cfg.ir_fp_rg_milli,
                              e->cfg.ir_fp_bg_milli,
                              e->cfg.colour_block_dist_milli, &e->awb);

    /* Check calm against the flap timestamp before flips_update rewrites it. */
    day_raise_update(e, in, now_ms);
    flips_update(e, now_ms);

    /* Learning runs in every mode, including manual night. */
    learn_tick(e, in, now_ms);

    if (!e->cfg.enabled || e->cfg.switch_by == NIGHT_SWITCH_MANUAL || in->manual) {
        e->cand = -1;
        e->auto_pending = 0;
        e->auto_streak_s = 0;
        e->probe_verdict = e->awb.valid ? NIGHT_VERDICT_STILL_IR
                                        : NIGHT_VERDICT_NO_STATS;
        return 0;
    }

    int cand = -1;
    int reason = 0;
    int fail_safe_hit = 0;
    int utc_min = (in->utc_sec > 0) ? (int)((in->utc_sec % 86400) / 60) : 0;
    int tz_off_min = 0;
    if (in->utc_sec >= NIGHT_UTC_VALID_MIN) {
        int d = in->local_min - utc_min;
        if (d >  720) d -= 1440;
        if (d < -720) d += 1440;
        tz_off_min = d;
    }

    int currently_night = (e->state != 0);

    /* -1 = "not applicable" for sources that have no dusk/dawn window. */
    if (e->cfg.switch_by != NIGHT_SWITCH_PICTURE_NEAR_SUN &&
        e->cfg.switch_by != NIGHT_SWITCH_PICTURE_NEAR_CLOCK)
        e->window_closed = -1;

    switch (e->cfg.switch_by) {
    case NIGHT_SWITCH_GPIO:
    case NIGHT_SWITCH_ADC:
        if (in->sensor_value < 0) {
            fail_safe_hit = 1;
            reason |= NIGHT_REASON_FAILSAFE;
        } else if (e->cfg.switch_by == NIGHT_SWITCH_GPIO) {
            int lit = in->sensor_value ? 1 : 0;
            if (e->cfg.sensor_invert) lit = !lit;
            cand = lit ? 0 : 1;
            reason |= NIGHT_REASON_SENSOR;
        } else {
            if (in->sensor_value > e->cfg.max_threshold) {
                cand = 1;
                reason |= NIGHT_REASON_SENSOR;
            } else if (in->sensor_value < e->cfg.min_threshold) {
                cand = 0;
                reason |= NIGHT_REASON_SENSOR;
            } else {
                cand = currently_night ? 1 : 0;   /* hysteresis: hold */
            }
        }
        break;

    case NIGHT_SWITCH_SUN:
        if (in->utc_sec < NIGHT_UTC_VALID_MIN ||
            (e->cfg.lat_mdeg == 0 && e->cfg.lon_mdeg == 0)) {
            /* No wall clock or no coordinates: fail safe, never guess. */
            fail_safe_hit = 1;
            reason |= NIGHT_REASON_FAILSAFE;
        } else if (e->sun_elev_mdeg <= e->cfg.sun_night_angle_mdeg) {
            cand = 1;
            reason |= NIGHT_REASON_SUN;
        } else if (e->sun_elev_mdeg >= e->cfg.sun_day_angle_mdeg) {
            cand = 0;
            reason |= NIGHT_REASON_SUN;
        } else {
            cand = currently_night ? 1 : 0;
        }
        break;

    case NIGHT_SWITCH_CLOCK:
        if (in->utc_sec < NIGHT_UTC_VALID_MIN) {
            fail_safe_hit = 1;
            reason |= NIGHT_REASON_FAILSAFE;
        } else {
            cand = min_in_range_wrap(in->local_min, e->cfg.night_from_min,
                                     e->cfg.day_from_min) ? 1 : 0;
            reason |= NIGHT_REASON_CLOCK;
        }
        break;

    case NIGHT_SWITCH_PICTURE_NEAR_SUN:
    case NIGHT_SWITCH_PICTURE_NEAR_CLOCK: {
        int want_sun = (e->cfg.switch_by == NIGHT_SWITCH_PICTURE_NEAR_SUN);
        int win = near_window_state(e, in, want_sun, tz_off_min);
        if (win < 0) {
            fail_safe_hit = 1;
            reason |= NIGHT_REASON_FAILSAFE;
            e->window_closed = -1;
            break;
        }
        e->window_closed = win;
        if (!currently_night) {
            int night = picture_wants_night(e, in, &reason);
            cand = (night < 0) ? -1 : night;
        } else {
            int day = picture_wants_day(e, in, &reason);
            if (day < 0) {
                /* No colour statistics: fail safe toward night, never day. */
                e->probe_verdict = NIGHT_VERDICT_NO_STATS;
                note_failsafe(e);
                cand = 1;
                reason |= NIGHT_REASON_FAILSAFE;
            } else if (day && win == 1) {
                e->days_refused_total++;
                e->probe_verdict = NIGHT_VERDICT_STILL_IR;
                cand = 1;
                reason = NIGHT_REASON_CLOCK;
            } else {
                cand = day ? 0 : 1;
            }
        }
        break;
    }

    case NIGHT_SWITCH_PICTURE:
    case NIGHT_SWITCH_GAIN:
    default:
        if (!currently_night) {
            int night = picture_wants_night(e, in, &reason);
            cand = (night < 0) ? -1 : night;
        } else {
            int day = picture_wants_day(e, in, &reason);
            if (day < 0) {
                e->probe_verdict = NIGHT_VERDICT_NO_STATS;
                note_failsafe(e);
                cand = 1;
                reason |= NIGHT_REASON_FAILSAFE;
            } else {
                cand = day ? 0 : 1;
            }
        }
        break;
    }

    if (fail_safe_hit) {
        note_failsafe(e);
        cand = e->cfg.fail_safe;
    } else if (!(reason & NIGHT_REASON_FAILSAFE)) {
        e->failsafe_active = 0;
    }

    if (cand < 0) {
        e->cand = -1;
        e->cand_since_ms = now_ms;
        e->auto_pending = 0;
        e->auto_streak_s = 0;
        return 0;
    }

    if (cand != e->cand) {
        e->cand = cand;
        e->cand_since_ms = now_ms;
    }

    int target_night = (cand == 1);
    int wants_change = (target_night != currently_night) ||
                       (target_night && !e->light_on);

    if (now_ms < e->lock_until_ms) {
        /* Post-transition lock: keep the decision quiet but do not lose the
         * fact that a candidate is forming. */
        e->auto_pending = wants_change ? 1 : 0;
        e->auto_streak_s = 0;
        e->auto_dwell_s = 0;
        return 0;
    }

    int streak = (int)((now_ms - e->cand_since_ms) / 1000);
    if (streak < 0) streak = 0;

    int dwell = target_night ? eff_night_dwell_s(&e->cfg)
                             : eff_day_dwell_s(&e->cfg) * e->flap_penalty;

    if (wants_change) {
        e->auto_pending = 1;
        e->auto_dwell_s = dwell;
        e->auto_streak_s = streak;
        if (streak >= dwell) {
            if (target_night) {
                if (!currently_night) {
                    out->action = NIGHT_DECIDE_NIGHT;
                    out->with_ir = 1;
                } else {
                    /* state 2 (night without IR, set manually): restore the
                     * illuminator. The engine never turns it off. */
                    out->action = NIGHT_DECIDE_NIGHT;
                    out->with_ir = 1;
                    reason |= NIGHT_REASON_RESTORE_IR;
                }
                commit_decision(e, now_ms, 1, reason);
            } else {
                out->action = NIGHT_DECIDE_DAY;
                out->with_ir = 0;
                commit_decision(e, now_ms, 0, reason);
            }
            out->reason = reason;
            return 0;
        }
    } else {
        e->auto_pending = 0;
        e->auto_dwell_s = dwell;
        e->auto_streak_s = streak;
    }

    if (currently_night && !e->awb.valid &&
        (e->cfg.switch_by == NIGHT_SWITCH_PICTURE ||
         e->cfg.switch_by == NIGHT_SWITCH_GAIN ||
         e->cfg.switch_by == NIGHT_SWITCH_PICTURE_NEAR_SUN ||
         e->cfg.switch_by == NIGHT_SWITCH_PICTURE_NEAR_CLOCK)) {
        e->probe_verdict = NIGHT_VERDICT_NO_STATS;
    }

    return 0;
}

/* =========================================================================
 * 10. Metrics
 * ========================================================================= */

void night_engine_metrics(const night_engine_t *e, long long now_ms,
                          night_metrics_t *out)
{
    memset(out, 0, sizeof(*out));

    int source = e->cfg.switch_by;
    if (source == NIGHT_SWITCH_PICTURE)
        source = e->cfg.use_relative_exp ? NIGHT_SWITCH_PICTURE : NIGHT_SWITCH_GAIN;

    out->night_enabled             = e->cfg.enabled;
    out->night_mode_source         = source;
    out->night_auto_gain_milli     = e->cfg.exp_pct * 10;
    out->night_day_threshold_milli = e->cfg.colour_day_pct * 10;
    out->night_auto_pending        = e->auto_pending;
    out->night_auto_dwell_seconds  = e->auto_dwell_s;
    out->night_auto_streak_seconds = e->auto_streak_s;
    out->night_probe_verdict       = e->probe_verdict;
    out->night_days_refused_total  = e->days_refused_total;
    out->night_window_closed       = e->window_closed;
    out->night_flips_1h            = e->flips_1h;
    out->night_flap_penalty        = e->flap_penalty;
    out->night_day_raise_pct       = e->day_raise_pct;
    out->night_since_last_transition_seconds =
        (e->last_transition_ms > 0)
            ? (int)((now_ms - e->last_transition_ms) / 1000) : -1;
    out->night_transitions_day_total   = e->transitions_day_total;
    out->night_transitions_night_total = e->transitions_night_total;

    out->night_colour_rg_milli      = e->awb.valid ? e->awb.rg_milli : 0;
    out->night_colour_bg_milli      = e->awb.valid ? e->awb.bg_milli : 0;
    out->night_colour_non_ir_pct    = e->awb.valid ? e->awb.non_ir_pct : -1;
    out->night_colour_dist_milli    = e->awb.valid ? e->awb.dist_milli : -1;
    out->night_fingerprint_rg_milli = e->cfg.ir_fp_rg_milli;
    out->night_fingerprint_bg_milli = e->cfg.ir_fp_bg_milli;
    out->night_fingerprint_age_seconds =
        (e->learned_at_ms > 0) ? (int)((now_ms - e->learned_at_ms) / 1000) : -1;
    out->night_failsafe_total       = e->failsafe_total;
    out->night_sun_elevation_mdeg   = e->sun_elev_mdeg;
    out->night_exp_spent_pct        = e->exp_spent_pct;
    out->night_total_gain           = e->total_gain;
    out->night_lum                  = e->lum;
    out->night_state                = e->state;

    out->light_enabled = e->light_on;
    /* Filter state and drive counters are filled in by night.c. */
}

/* =========================================================================
 * 11. Name tables (control.c / WebUI text protocol)
 * ========================================================================= */

static const struct { int id; const char *name; } g_switch_names[] = {
    { NIGHT_SWITCH_MANUAL,             "manual"             },
    { NIGHT_SWITCH_GPIO,               "gpio"               },
    { NIGHT_SWITCH_GAIN,               "gain"               },
    { NIGHT_SWITCH_ADC,                "adc"                },
    { NIGHT_SWITCH_PICTURE,            "picture"            },
    { NIGHT_SWITCH_SUN,                "sun"                },
    { NIGHT_SWITCH_CLOCK,              "clock"              },
    { NIGHT_SWITCH_PICTURE_NEAR_SUN,   "picture_near_sun"   },
    { NIGHT_SWITCH_PICTURE_NEAR_CLOCK, "picture_near_clock" },
};

const char *night_engine_switch_name(int switch_by)
{
    for (unsigned i = 0; i < sizeof(g_switch_names) / sizeof(g_switch_names[0]); i++)
        if (g_switch_names[i].id == switch_by) return g_switch_names[i].name;
    return "unknown";
}

int night_engine_name_to_switch(const char *name)
{
    if (!name) return -1;
    for (unsigned i = 0; i < sizeof(g_switch_names) / sizeof(g_switch_names[0]); i++)
        if (strcmp(g_switch_names[i].name, name) == 0) return g_switch_names[i].id;
    if (strcmp(name, "auto") == 0) return NIGHT_SWITCH_PICTURE;
    if (strcmp(name, "colour") == 0 || strcmp(name, "color") == 0)
        return NIGHT_SWITCH_PICTURE;
    return -1;
}

static const struct { int id; const char *name; } g_day_source_names[] = {
    { NIGHT_DAY_SOURCE_COLOR,        "color"        },
    { NIGHT_DAY_SOURCE_COLOR_OR_EXP, "color_or_exp" },
    { NIGHT_DAY_SOURCE_EXP,          "exp"          },
};

const char *night_engine_day_source_name(int day_source)
{
    for (unsigned i = 0; i < sizeof(g_day_source_names) / sizeof(g_day_source_names[0]); i++)
        if (g_day_source_names[i].id == day_source) return g_day_source_names[i].name;
    return "unknown";
}

int night_engine_name_to_day_source(const char *name)
{
    if (!name) return -1;
    if (strcmp(name, "colour") == 0) return NIGHT_DAY_SOURCE_COLOR;
    for (unsigned i = 0; i < sizeof(g_day_source_names) / sizeof(g_day_source_names[0]); i++)
        if (strcmp(g_day_source_names[i].name, name) == 0) return g_day_source_names[i].id;
    return -1;
}
