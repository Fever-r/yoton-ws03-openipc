#pragma once
#include <stdint.h>
#include <stddef.h>

#include "night_engine.h"

int  night_start(void);
void night_stop(void);

typedef enum {
    NIGHT_MODE_AUTO              = 0,
    NIGHT_MODE_FORCE_DAY         = 1,
    NIGHT_MODE_FORCE_NIGHT       = 2,
    NIGHT_MODE_FORCE_NIGHT_NO_IR = 3,
} night_override_t;

/* One settings contract, both stacks (MAJESTIC_NIGHTMODE_MAP.md §7):
 * Majestic's nightMode names and meanings in the WS03's own units, plus the
 * WS03 extras. Every existing key (trigger_hw_exp, day_hw_exp,
 * confirm_samples, lock_ms, override) keeps its old meaning. */
typedef struct {
    /* legacy / always-present */
    uint32_t         trigger_hw_exp;
    uint32_t         day_hw_exp;
    int              confirm_samples;
    int              use_confirm_samples;   /* 1 = legacy ms timing wins        */
    int              lock_ms;
    night_override_t override;

    /* unified NV contract */
    int      switch_by;                 /* night_switch_by_t                  */
    int      day_source;                /* night_day_source_t                 */
    int      exp_pct;                   /* night.exp_pct                      */
    int      use_relative_exp;          /* night.use_relative_exp             */
    uint32_t ae_ceiling;                /* 100 % of the AE range              */
    uint32_t total_gain_max;            /* night.total_gain_max (0 = legacy)  */
    int      starve_lum;                /* night.starve_lum                   */
    int      color_day_pct;             /* night.color_day_pct                */
    int      color_block_dist_milli;    /* night.color_block_dist (milli)     */
    int      ir_fp_rg_milli;            /* night.ir_fp_rg    (milli)          */
    int      ir_fp_bg_milli;            /* night.ir_fp_bg    (milli)          */
    int      auto_night_delay_s;        /* night.auto_night_delay             */
    int      auto_day_delay_s;          /* night.auto_day_delay               */
    int      transition_ms;             /* night.transition_ms                */
    int      monitor_delay_s;           /* night.monitor_delay                */
    int      night_from_min;            /* night.night_from (minutes of day)  */
    int      day_from_min;              /* night.day_from                     */
    int      window_minutes;            /* night.window_minutes               */
    int      lat_mdeg;                  /* night.lat  (degrees * 1000)        */
    int      lon_mdeg;                  /* night.lon  (degrees * 1000)        */
    int      sun_night_angle_mdeg;      /* night.sun_night_angle              */
    int      sun_day_angle_mdeg;        /* night.sun_day_angle                */
    int      sensor_gpio;               /* night.sensor_gpio (-1 = none)      */
    int      sensor_invert;             /* night.sensor_invert                */
    int      adc_channel;               /* night.adc_channel                  */
    int      min_threshold;             /* night.min_threshold                */
    int      max_threshold;             /* night.max_threshold                */
    int      color_to_gray;             /* night.color_to_gray                */
    int      fail_safe;                 /* night.fail_safe (NIGHT default)    */
    int      enabled;                   /* automatic policy on/off            */
} night_tuning_t;

void night_get_tuning(night_tuning_t *out);
void night_set_tuning(const night_tuning_t *in);

/* Seed the published defaults (night.exp_pct, night.ir_fp_rg/bg,
 * night.color_block_dist, night.color_day_pct) from the
 * active SensorProfile row. main() calls this once, right after it selects the
 * profile and before control_start(), so the row is authoritative and an
 * SC3336 calibration is one edited table row. Safe to call again: any value
 * the user has already SET is overwritten only by a later call, and only
 * main() calls it. */
void night_apply_sensor_profile(void);

int  night_is_night(void);       /* 0 = day, 1 = night (with IR), 2 = night_no_ir */

/* Snapshot of the engine's metrics; hardware counters (IR-cut drives, LED
 * state) are filled in from ircut.c so control.c needs one call only. */
int  night_metrics(night_metrics_t *out);

/* Learn the IR fingerprint from NIGHT_LEARN_SAMPLES samples taken while in
 * night mode with IR LED on. Blocks up to timeout_ms; returns 0 and the new
 * values, -1 on a rejected sample set, -2 when not in night+IR, -3 on timeout.
 * Never changes day/night state and never turns the illuminator off. */
int  night_learn_fingerprint(int timeout_ms, int *rg_milli, int *bg_milli);

/* Non-blocking variant for the monitor loop / WebUI: 0 = started,
 * -1 = not in night+IR, -2 = already learning. */
int  night_learn_start(void);
int  night_learn_active(void);
