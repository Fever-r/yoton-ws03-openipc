#pragma once
/* -------------------------------------------------------------------------
 * night_engine — pure-C night-vision policy engine (stage 6d + 7b, Phase C).
 *
 * This file is the WS03's unified "One settings contract, both stacks" policy
 * (MAJESTIC_NIGHTMODE_MAP.md §7): Majestic's nightMode names and meanings,
 * plus the WS03 extras the hardware needs. It contains NO hardware access,
 * NO threads, NO sysfs, NO ioctl and NO libm: the caller (night.c) reads the
 * AE and AWB statistics and the optional GPIO/ADC sensor, then acts on the
 * decision it gets back. That is what lets the exact same source compile for
 * arm-openipc-linux-musleabi and run in the host test suite against the real
 * Phase B logs.
 *
 * HARD RULE (User 2026-11-28 15:09, corrected 17:08): the firmware NEVER cuts
 * or dims the IR LEDs to measure ambient light. There is no lamp-down probe in
 * this engine and there must never be one. Day is decided from colour (AWB
 * block statistics), the sun, the clock, an external sensor, or a manual
 * command — never by turning the illuminator off. Automatic IR LED *on/off*
 * control with day/night IS required and is expressed here as
 * night_decision_t.with_ir.
 *
 * All distances/thresholds are integer milli-units (0.001 = 1) so no floating
 * point and no -lm is needed on either build:
 *   b9_rg_milli = env_r[9] * 1000 / env_g[9]      (bin 9, what Anyka's own
 *   b9_bg_milli = env_b[9] * 1000 / env_g[9]       day/night code reads)
 *   block distance = sqrt(drg^2 + dbg^2) in milli-units, compared squared.
 * ------------------------------------------------------------------------- */

#include <stdint.h>

#define NIGHT_AWB_BINS          10
#define NIGHT_AWB_ROWS          24
#define NIGHT_AWB_COLS          32
#define NIGHT_AWB_BLOCKS        (NIGHT_AWB_ROWS * NIGHT_AWB_COLS)   /* 768 */
#define NIGHT_LEARN_SAMPLES     5
#define NIGHT_FLIP_RING         64   /* >= 60 flips/h: lock 60 s each way caps a cycle at 120 s */

/* Valid-time gate: 1700000000 = 2023-11-14T22:13:20Z. Below it the wall clock
 * has not been set by NTP yet (the WS03 has no RTC battery). */
#define NIGHT_UTC_VALID_MIN     1700000000LL

/* -------------------------------------------------------------------------
 * switchBy — which source decides day/night when automatic.
 * Reported as night_mode_source; Majestic's picture mode has two forms
 * (4 = relative "exposure spent", 2 = legacy absolute gain).
 * ------------------------------------------------------------------------- */
typedef enum {
    NIGHT_SWITCH_MANUAL             = 0,   /* follow night.mode only          */
    NIGHT_SWITCH_GPIO               = 1,   /* external digital photocell       */
    NIGHT_SWITCH_GAIN               = 2,   /* picture, absolute gain (legacy)  */
    NIGHT_SWITCH_ADC                = 3,   /* external SARADC photocell        */
    NIGHT_SWITCH_PICTURE            = 4,   /* picture, relative exposure spent */
    NIGHT_SWITCH_SUN                = 5,   /* solar elevation                  */
    NIGHT_SWITCH_CLOCK              = 6,   /* local time of day                */
    NIGHT_SWITCH_PICTURE_NEAR_SUN   = 7,   /* picture, only near dawn/dusk sun */
    NIGHT_SWITCH_PICTURE_NEAR_CLOCK = 8,   /* picture, only near set times     */
} night_switch_by_t;

/* How the picture source decides it is DAY again (night -> day). */
typedef enum {
    NIGHT_DAY_SOURCE_COLOR       = 0,   /* colour blocks vs IR fingerprint (default) */
    NIGHT_DAY_SOURCE_COLOR_OR_EXP= 1,   /* ... or hw_exp below night.day_hw_exp      */
    NIGHT_DAY_SOURCE_EXP         = 2,   /* exposure only (no colour available)       */
} night_day_source_t;

/* fail-safe direction when a sensor/clock is unreadable or unset. */
typedef enum {
    NIGHT_FAIL_SAFE_DAY   = 0,
    NIGHT_FAIL_SAFE_NIGHT = 1,   /* default: keep the illuminator on */
} night_fail_safe_t;

/* night_probe_verdict — 0/1/2 exactly as reported to Majestic-compatible
 * metrics. There is no "lamp-down" value: the engine cannot express one. */
typedef enum {
    NIGHT_VERDICT_STILL_IR    = 0,   /* refused / no day confirmation yet */
    NIGHT_VERDICT_DAY_COLOUR  = 1,   /* confirmed day by colour            */
    NIGHT_VERDICT_NO_STATS    = 2,   /* AWB stats unavailable -> fail-safe */
} night_probe_verdict_t;

/* -------------------------------------------------------------------------
 * Configuration — one struct, every knob. Defaults in night_engine_defaults().
 * ------------------------------------------------------------------------- */
typedef struct {
    int      switch_by;                 /* night_switch_by_t                  */
    int      day_source;                /* night_day_source_t                 */
    int      colour_day_pct;            /* 0..100, default 35                 */
    int      colour_block_dist_milli;   /* 0..1000, default 50 (0.05)         */
    int      ir_fp_rg_milli;            /* IR fingerprint R/G, default 1011   */
    int      ir_fp_bg_milli;            /* IR fingerprint B/G, default 1053   */

    int      exp_pct;                   /* 1..100 of the AE ceiling, def 55   */
    int      use_relative_exp;          /* 1 = relative (default), 0 = legacy */
    uint32_t trigger_hw_exp;            /* legacy absolute night threshold    */
    uint32_t day_hw_exp;                /* legacy absolute day threshold      */
    uint32_t ae_ceiling;                /* hw_exp that counts as 100 %, 8192  */
    /* Unified total-gain policy (ov12). 0 = off: the exp_pct / ISP / SGAIN
     * rules above decide, exactly as before. */
    uint32_t total_gain_max;            /* a*d*isp >> 16 at or above = night  */
    int      starve_lum;                /* pegged a_gain and lum <= this = night */

    int      auto_night_delay_s;        /* dwell before day -> night, 10 s    */
    int      auto_day_delay_s;          /* dwell before night -> day,  30 s   */
    int      confirm_samples;           /* legacy night.confirm_samples       */
    int      confirm_tick_ms;           /* tick the legacy count assumed, 100 */
    int      use_confirm_samples;       /* 1 = legacy timing wins both ways   */
    int      lock_ms;                   /* post-transition lock, 60000        */
    int      transition_delay_ms;       /* 0..5000, default 500               */
    int      monitor_delay_s;           /* picture evaluation period, 1 s     */

    int      night_from_min;            /* 20:00 = 1200                       */
    int      day_from_min;              /* 07:00 =  420                       */
    int      window_minutes;            /* +- around dawn/dusk, default 30    */
    int      lat_mdeg;                  /* latitude  * 1000, 0 = unset        */
    int      lon_mdeg;                  /* longitude * 1000, 0 = unset        */
    int      sun_night_angle_mdeg;      /* -6000 = -6 deg (civil twilight)    */
    int      sun_day_angle_mdeg;        /* -4000 = -4 deg                     */

    int      sensor_gpio;               /* >= 0 enables the digital source    */
    int      sensor_invert;             /* 1 = active-low photocell           */
    int      adc_channel;               /* 0..2 on modded boards              */
    int      min_threshold;             /* ADC: below = day                   */
    int      max_threshold;             /* ADC: above = night (hysteresis)    */

    int      color_to_gray;             /* night picture desaturates          */
    int      fail_safe;                 /* night_fail_safe_t                  */
    int      enabled;                   /* 1 = automatic policy runs          */
} night_engine_cfg_t;

/* -------------------------------------------------------------------------
 * One AWB sample, hardware-independent. isp.c computes the per-block ratios
 * from the raw 24x32 R/G/B grids (g == 0 blocks are marked NIGHT_BLOCK_INVALID);
 * the host replay harness fills them from the Phase B logs.
 * ------------------------------------------------------------------------- */
#define NIGHT_BLOCK_INVALID  (-2147483647 - 1)   /* INT32_MIN: block had g == 0 */

typedef struct {
    int      valid;                 /* 0 = ioctl failed / unusable            */
    uint32_t b9_cnt;                /* env_cnt[9]; frame population, not light*/
    int      b9_rg_milli;
    int      b9_bg_milli;
    const int *block_rg_milli;      /* NIGHT_AWB_BLOCKS entries, or NULL      */
    const int *block_bg_milli;      /* NIGHT_AWB_BLOCKS entries, or NULL      */
    int      block_count;           /* entries present (0 = no grid)          */
} night_awb_stats_t;

typedef struct {
    int      valid;
    int      rg_milli;
    int      bg_milli;
    int      non_ir_pct;            /* 0..100 of the valid blocks             */
    int      dist_milli;            /* bin-9 distance from the fingerprint    */
    int      blocks_valid;          /* blocks with g > 0                      */
    int      blocks_non_ir;
} night_awb_result_t;

/* -------------------------------------------------------------------------
 * Inputs for one step. Anything the caller could not read is 0 / -1.
 * ------------------------------------------------------------------------- */
typedef struct {
    int      have_ae;               /* 1 when hw_exp etc. are valid           */
    int      hw_exp;                /* analog gain, legacy name (256 = 1x)   */
    int      hw_sgain;              /* 256 = 1x                               */
    int      hw_isp;                /* 256 = 1x                               */
    int      lum;
    night_awb_stats_t awb;          /* valid only when read                    */
    long long utc_sec;              /* wall clock, < 1700000000 = not synced   */
    int      local_min;             /* local minutes of day, 0..1439          */
    int      sensor_value;          /* GPIO level 0/1 or ADC raw; -1 = n/a    */
    int      light_on;              /* IR LED physically on (0/1)             */
    int      manual;                /* 1 = a manual override owns the state:
                                     * still samples AWB (for learning) but
                                     * never emits a decision               */
} night_inputs_t;

typedef enum {
    NIGHT_DECIDE_NONE  = 0,
    NIGHT_DECIDE_DAY   = 1,
    NIGHT_DECIDE_NIGHT = 2,
} night_action_t;

/* Why a decision was taken (bitmask, for logging only). */
#define NIGHT_REASON_EXP        0x0001
#define NIGHT_REASON_ISP_GAIN   0x0002
#define NIGHT_REASON_SGAIN      0x0004
#define NIGHT_REASON_COLOUR     0x0008
#define NIGHT_REASON_EXP_DAY    0x0010
#define NIGHT_REASON_SUN        0x0020
#define NIGHT_REASON_CLOCK      0x0040
#define NIGHT_REASON_SENSOR     0x0080
#define NIGHT_REASON_FAILSAFE   0x0100
#define NIGHT_REASON_RESTORE_IR 0x0200
#define NIGHT_REASON_TOTAL_GAIN 0x0400
#define NIGHT_REASON_STARVED    0x0800
/* Every reason that means "the picture is too dark for day". */
#define NIGHT_REASON_DARK_MASK  (NIGHT_REASON_EXP | NIGHT_REASON_ISP_GAIN | \
                                 NIGHT_REASON_SGAIN | NIGHT_REASON_TOTAL_GAIN | \
                                 NIGHT_REASON_STARVED)

/* 256 = 1x in every gain field, so the product of the three is scaled back
 * by 2^16: 8192 * 256 * 256 >> 16 = 8192 (32x), 8192 * 256 * 768 >> 16 =
 * 24576 (96x). */
#define NIGHT_GAIN_UNITY        256
#define NIGHT_TOTAL_GAIN_LIMIT  16777216u   /* 65536x: night.total_gain_max cap */

typedef struct {
    int      action;                /* night_action_t                         */
    int      with_ir;               /* 1 for a night decision                 */
    int      reason;                /* NIGHT_REASON_*                         */
} night_decision_t;

/* -------------------------------------------------------------------------
 * Metrics — the Majestic-compatible series plus WS03 extras. Field names map
 * 1:1 to the METRICS text exposition in control.c and to the WebUI keys.
 * ------------------------------------------------------------------------- */
typedef struct {
    int      night_enabled;
    int      night_mode_source;
    int      night_auto_gain_milli;       /* exp_pct * 10                       */
    int      night_day_threshold_milli;   /* colour_day_pct * 10                */
    int      night_auto_pending;
    int      night_auto_dwell_seconds;
    int      night_auto_streak_seconds;
    int      night_probe_verdict;
    unsigned long night_days_refused_total;
    int      night_window_closed;
    int      night_flips_1h;
    int      night_flap_penalty;
    int      night_day_raise_pct;
    int      night_since_last_transition_seconds;
    unsigned long night_transitions_day_total;
    unsigned long night_transitions_night_total;
    int      ircut_enabled;
    unsigned long ircut_drives_day_total;
    unsigned long ircut_drives_night_total;
    unsigned long ircut_drives_skipped_total;
    int      light_enabled;
    int      night_colour_rg_milli;
    int      night_colour_bg_milli;
    int      night_colour_non_ir_pct;
    int      night_colour_dist_milli;
    int      night_fingerprint_rg_milli;
    int      night_fingerprint_bg_milli;
    int      night_fingerprint_age_seconds;
    unsigned long night_failsafe_total;
    int      night_sun_elevation_mdeg;
    int      night_exp_spent_pct;
    uint32_t night_total_gain;            /* last a*d*isp >> 16, 256 = 1x      */
    int      night_lum;                   /* last AE luma, -1 = no AE          */
    int      night_state;                 /* 0 day / 1 night / 2 night_no_ir   */
} night_metrics_t;

/* -------------------------------------------------------------------------
 * Runtime state. Allocate statically in night.c (never on a thread stack).
 * ------------------------------------------------------------------------- */
typedef struct {
    night_engine_cfg_t cfg;

    int      state;                     /* 0 day, 1 night (IR), 2 night_no_ir */
    int      light_on;

    long long last_step_ms;
    long long cand_since_ms;            /* when the current candidate started */
    int       cand;                     /* -1 none, 0 day, 1 night, 2 failsafe*/
    long long lock_until_ms;
    long long last_transition_ms;
    long long day_entry_ms;
    long long flap_window_ms;           /* derived: 300 s                     */
    int       day_entry_pct;            /* non_ir_pct when day was last chosen */
    int       day_raise_pct;            /* failed-day memory: extra pp needed  */
    long long day_raise_bright_since_ms; /* 0 when bright streak is inactive   */

    int       flap_penalty;             /* 1..8                               */
    long long last_flap_ms;
    long long flips_ring[NIGHT_FLIP_RING];
    int       flips_n;
    int       flips_head;
    int       flips_1h;

    unsigned long days_refused_total;
    unsigned long failsafe_total;
    unsigned long transitions_day_total;
    unsigned long transitions_night_total;
    int       failsafe_active;

    int       auto_pending;
    int       auto_dwell_s;
    int       auto_streak_s;
    int       probe_verdict;
    int       window_closed;

    int       exp_spent_pct;
    uint32_t  total_gain;
    int       lum;
    int       sun_elev_mdeg;

    night_awb_result_t awb;             /* last evaluated sample              */

    int       learn_active;
    int       learn_n;
    long long learn_rg_sum;
    long long learn_bg_sum;
    long long learned_at_ms;            /* 0 = never learned                  */
} night_engine_t;

/* ---- lifecycle ---------------------------------------------------------- */
void night_engine_defaults(night_engine_cfg_t *cfg);
void night_engine_clamp(night_engine_cfg_t *cfg);
void night_engine_init(night_engine_t *e, const night_engine_cfg_t *cfg,
                       long long now_ms, int initial_state);
int  night_engine_set_cfg(night_engine_t *e, const night_engine_cfg_t *cfg);
/* Called after night.c performs a transition itself (manual override). Keeps
 * the state and the lock truthful; never feeds the flip ring, the flap
 * penalty or the failed-day memory, which score the automatic policy only. */
void night_engine_set_state(night_engine_t *e, int state, int light_on, long long now_ms);

/* ---- the policy --------------------------------------------------------- */
void night_engine_awb_eval(const night_awb_stats_t *s,
                           int ir_fp_rg_milli, int ir_fp_bg_milli,
                           int block_dist_milli, night_awb_result_t *out);
int  night_engine_step(night_engine_t *e, const night_inputs_t *in,
                       long long now_ms, night_decision_t *out);

/* ---- learn IR fingerprint ---------------------------------------------- */
int  night_engine_learn_fp_begin(night_engine_t *e);
int  night_engine_learn_fp_sample(night_engine_t *e, const night_awb_stats_t *awb,
                                  long long now_ms);
int  night_engine_learn_fp_finish(night_engine_t *e, long long now_ms,
                                  int *rg_milli, int *bg_milli);
int  night_engine_learn_active(const night_engine_t *e);
int  night_engine_learn_count(const night_engine_t *e);

/* ---- telemetry ---------------------------------------------------------- */
void night_engine_metrics(const night_engine_t *e, long long now_ms, night_metrics_t *out);

/* ---- small helpers exported for tests and control.c --------------------- */
int  night_engine_isqrt(int64_t x);                       /* integer sqrt        */
/* a_gain * d_gain * isp_d_gain >> 16, rounded, saturating at UINT32_MAX.
 * d_gain and isp_d_gain below 1x (an unset or unreadable field) count as 1x. */
uint32_t night_engine_total_gain(uint32_t a_gain, uint32_t d_gain, uint32_t isp_d_gain);
int  night_engine_solar_elevation_mdeg(long long utc_sec, int lat_mdeg, int lon_mdeg);
int  night_engine_name_to_switch(const char *name);        /* -1 unknown          */
const char *night_engine_switch_name(int switch_by);
const char *night_engine_day_source_name(int day_source);
int  night_engine_name_to_day_source(const char *name);    /* -1 unknown          */
