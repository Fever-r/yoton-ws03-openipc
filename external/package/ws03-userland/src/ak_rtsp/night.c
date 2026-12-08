#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>

#include "ak_ioctls.h"
#include "isp.h"
#include "ak_rtsp.h"
#include "ircut.h"
#include "ae.h"
#include "night_engine.h"
#include "night.h"
#include "control.h"

/* WS03 calibrated legacy defaults (hw_exp measured 2026-11-26 on the WS03,
 * board open) — kept so an existing install behaves identically:
 * - day-mode readings: full room light 2756-3296 (dim and dark sit at the 8192 ceiling)
 * - night-mode (IR on) readings: full room light 1723, dim 5841-6944, dark 8190 (at the ceiling)
 * - NIGHT_TRIGGER_HW_EXP = 5000 (full-light readings stay in DAY, dim and dark go to NIGHT)
 * - DAY_TRIGGER_HW_EXP = 2500 (full-light 1723 returns to DAY, dim 5841+ stays in NIGHT)
 * The generic NV baseline (Phase C) uses the relative exposure-spent form by
 * default; night.use_relative_exp=0 restores these absolute values exactly. */
#define NIGHT_TRIGGER_HW_EXP   5000
#define DAY_TRIGGER_HW_EXP     2500
#define LOCK_MS               60000
#define STARTUP_GRACE_MS       5000

#define TICK_US               100000   /* 100 ms: manual overrides act fast */
#define LEARN_TICK_MS          500     /* ~2.5 s for the 5 learn samples   */
#define LEARN_TIMEOUT_MS     20000

static volatile int g_night_running;
static pthread_t    g_night_tid;
/* Set only after pthread_create succeeds. musl's pthread_t is a pointer, so
 * joining the zero BSS value (thread never created) is a NULL deref and
 * SIGSEGV. main's error path always calls night_stop(), including when
 * night_start() never ran (missing /dev, VI/ISP ioctl error). */
static int          g_night_started;

/* 0 = day, 1 = night (IR on), 2 = night_no_ir */
static volatile int g_night_state = 0;

/* The engine is the policy; g_tuning is the published settings snapshot that
 * control.c reads and writes. Only the monitor thread steps the engine; the
 * control thread reads telemetry and asks for a learn, so those short touches
 * take g_engine_lock (engine lock outermost, learn lock inside it). */
static night_engine_t  g_engine;
static int             g_engine_live = 0;
static volatile int    g_cfg_dirty = 1;
static pthread_mutex_t g_engine_lock = PTHREAD_MUTEX_INITIALIZER;

/* Learn handshake (control thread asks, monitor thread samples). */
static pthread_mutex_t g_learn_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int    g_learn_request;
static volatile int    g_learn_done;
static volatile int    g_learn_result;      /* 0 ok, -1 rejected */
static volatile int    g_learn_rg;
static volatile int    g_learn_bg;
static long long       g_learn_since_ms;

static int g_isp_profile = -1;              /* -1 unknown, 0 day, 1 night */

static night_tuning_t g_tuning = {
    .trigger_hw_exp        = NIGHT_TRIGGER_HW_EXP,
    .day_hw_exp            = DAY_TRIGGER_HW_EXP,
    .confirm_samples       = 10,
    .use_confirm_samples   = 0,
    .lock_ms               = LOCK_MS,
    .override              = NIGHT_MODE_AUTO,

    .switch_by             = NIGHT_SWITCH_PICTURE,
    .day_source            = NIGHT_DAY_SOURCE_COLOR,
    /* The three per-sensor values below are seeded from the active
     * SensorProfile row by night_apply_sensor_profile(), called from main()
     * before control_start(); 0 here means "not seeded yet". */
    .exp_pct               = 0,
    .use_relative_exp      = 1,
    .ae_ceiling            = 8192,
    .total_gain_max        = 32768,    /* see night_engine_defaults() */
    .starve_lum            = 20,
    .color_day_pct         = 35,
    .color_block_dist_milli= 50,
    .ir_fp_rg_milli        = 0,
    .ir_fp_bg_milli        = 0,
    .auto_night_delay_s    = 10,
    .auto_day_delay_s      = 30,
    .transition_ms         = 500,
    .monitor_delay_s       = 1,
    .night_from_min        = 20 * 60,
    .day_from_min          = 7 * 60,
    .window_minutes        = 30,
    .lat_mdeg              = 0,
    .lon_mdeg              = 0,
    .sun_night_angle_mdeg  = -6000,
    .sun_day_angle_mdeg    = -4000,
    .sensor_gpio           = -1,
    .sensor_invert         = 0,
    .adc_channel           = 0,
    .min_threshold         = 500,
    .max_threshold         = 2000,
    .color_to_gray         = 0,
    .fail_safe             = NIGHT_FAIL_SAFE_NIGHT,
    .enabled               = 1,
};

/* Audit B F15: the 10 Hz monitor and the control thread share this snapshot.
 * A ~200-byte struct copy is not atomic on ARMv5, so a reader could see a mix
 * of two configs for one tick.  Two short critical sections settle it; the
 * engine keeps its own g_engine_lock for the policy state. */
static pthread_mutex_t g_tuning_lock = PTHREAD_MUTEX_INITIALIZER;

void night_get_tuning(night_tuning_t *out)
{
    pthread_mutex_lock(&g_tuning_lock);
    *out = g_tuning;
    pthread_mutex_unlock(&g_tuning_lock);
}

void night_set_tuning(const night_tuning_t *in)
{
    pthread_mutex_lock(&g_tuning_lock);
    g_tuning = *in;
    pthread_mutex_unlock(&g_tuning_lock);
    g_cfg_dirty = 1;
}

void night_apply_sensor_profile(void)
{
    pthread_mutex_lock(&g_tuning_lock);
    g_tuning.exp_pct             = g_sensor_profile->night_exp_pct;
    g_tuning.ir_fp_rg_milli      = g_sensor_profile->night_ir_fp_rg_milli;
    g_tuning.ir_fp_bg_milli      = g_sensor_profile->night_ir_fp_bg_milli;
    g_tuning.color_block_dist_milli = g_sensor_profile->night_colour_block_dist_milli;
    g_tuning.color_day_pct       = g_sensor_profile->night_colour_day_pct;
    pthread_mutex_unlock(&g_tuning_lock);
    g_cfg_dirty = 1;
}

int night_is_night(void) { return g_night_state; }

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* -------------------------------------------------------------------------
 * tuning <-> engine config
 * ------------------------------------------------------------------------- */
static void cfg_from_tuning(const night_tuning_t *t, night_engine_cfg_t *c)
{
    night_engine_defaults(c);
    c->switch_by                = t->switch_by;
    c->day_source               = t->day_source;
    c->colour_day_pct           = t->color_day_pct;
    c->colour_block_dist_milli  = t->color_block_dist_milli;
    c->ir_fp_rg_milli           = t->ir_fp_rg_milli;
    c->ir_fp_bg_milli           = t->ir_fp_bg_milli;
    c->exp_pct                  = t->exp_pct;
    c->use_relative_exp         = t->use_relative_exp;
    c->trigger_hw_exp           = t->trigger_hw_exp;
    c->day_hw_exp               = t->day_hw_exp;
    c->ae_ceiling               = t->ae_ceiling;
    c->total_gain_max           = t->total_gain_max;
    c->starve_lum               = t->starve_lum;
    c->auto_night_delay_s       = t->auto_night_delay_s;
    c->auto_day_delay_s         = t->auto_day_delay_s;
    c->confirm_samples          = t->confirm_samples;
    c->use_confirm_samples      = t->use_confirm_samples;
    c->lock_ms                  = t->lock_ms;
    c->transition_delay_ms      = t->transition_ms;
    c->monitor_delay_s          = t->monitor_delay_s;
    c->night_from_min           = t->night_from_min;
    c->day_from_min             = t->day_from_min;
    c->window_minutes           = t->window_minutes;
    c->lat_mdeg                 = t->lat_mdeg;
    c->lon_mdeg                 = t->lon_mdeg;
    c->sun_night_angle_mdeg     = t->sun_night_angle_mdeg;
    c->sun_day_angle_mdeg       = t->sun_day_angle_mdeg;
    c->sensor_gpio              = t->sensor_gpio;
    c->sensor_invert            = t->sensor_invert;
    c->adc_channel              = t->adc_channel;
    c->min_threshold            = t->min_threshold;
    c->max_threshold            = t->max_threshold;
    c->color_to_gray            = t->color_to_gray;
    c->fail_safe                = t->fail_safe;
    c->enabled                  = t->enabled;
    night_engine_clamp(c);
}

/* Publish engine-side values that the engine may legitimately change itself
 * (a learned fingerprint) back into g_tuning, so GET sees them. */
static void tuning_from_engine(void)
{
    const night_engine_cfg_t *c = &g_engine.cfg;
    pthread_mutex_lock(&g_tuning_lock);
    g_tuning.ir_fp_rg_milli = c->ir_fp_rg_milli;
    g_tuning.ir_fp_bg_milli = c->ir_fp_bg_milli;
    pthread_mutex_unlock(&g_tuning_lock);
}

/* -------------------------------------------------------------------------
 * Hardware actions
 * ------------------------------------------------------------------------- */
/* Called after the day/night calibration reload to restore the AE ceiling
 * and anti-flicker step alongside the selected frame rate. */
static int set_frame_rate(int fps, int vts)
{
    int rc = isp_set_frame_rate(fps, vts);
    if (rc != 0)
        fprintf(stderr, "[night] %lld frame rate %d fps not accepted\n", now_ms(), fps);

    /* The sensor's exposure cap (VTS - margin) and the mains exposure step
     * are separate: a frame period covers whole half-cycles in the default
     * modes, but the AE cannot integrate for the entire frame. */
    ae_tuning_t t;
    ae_get_tuning(&t);
    t.exp_max = vts - g_sensor_profile->exp_margin;
    if (ae_set_tuning(&t) != 0) {
        fprintf(stderr, "[night] %lld failed to restore AE tuning\n", now_ms());
        return -1;
    }
    return rc;
}

static void apply_gray(int gray)
{
    /* night.color_to_gray: Majestic's colorToGray. control.c owns the split
     * between the user's saturation and this temporary -50 override, so the
     * value survives the next enter_day() (overhaul ov2). */
    control_apply_gray(gray);
}

static void enter_night(int with_ir)
{
    night_tuning_t t;
    night_get_tuning(&t);
    /* ov8 soak audit: every transition now carries a monotonic stamp, so a
     * log can be aligned with the transport timeline and with the seq/ts
     * counters without guessing. */
    printf("[night] %lld switching to NIGHT mode (with_ir=%d, sensor=%s)\n",
           now_ms(), with_ir, g_sensor_profile->name);

    ircut_switch_ex(1, with_ir);

    /* Let the latch settle before reloading the night calibration, so the ISP
     * meters the scene through the filter that is actually in place. */
    if (t.transition_ms > 0) usleep((useconds_t)t.transition_ms * 1000);

    if (g_isp_profile != 1) {
        if (isp_pipeline_init_night() != 0)
            fprintf(stderr, "[night] night ISP calibration unavailable\n");
        else {
            /* The night subfile restores its own readout order, so the
             * requested flip/mirror has to be sent again here. */
            isp_flip_mirror_reapply();
            isp_reset_picture_baselines();
            /* Audit B F2: the reload restores the profile's own saturation,
             * contrast, brightness and sharpness.  Re-apply what the user
             * asked for, before apply_gray() (which owns saturation at
             * night) so the numbers GET reports stay true. */
            control_reapply_picture();
            control_reset_wb_auto();   /* the reloaded calibration carries auto WB */
            g_isp_profile = 1;
        }
        /* After the reload (see set_frame_rate()); also re-sends the AE tuning. */
        int fps = video_fps_for_mode(g_cfg_fps, 1);
        int vts = SENSOR_VTS(fps);
        int fr = set_frame_rate(fps, vts);
        printf("[night] %lld NIGHT profile %s: isp=%s rate=%d fps vts=%d frame_rate=%s\n",
               now_ms(), g_isp_profile == 1 ? "applied" : "FAILED",
               isp_active_conf_path(), fps, vts,
               fr == 0 ? "ok" : "failed");
    }
    apply_gray(t.color_to_gray);
    g_night_state = with_ir ? 1 : 2;
}

static void enter_day(void)
{
    night_tuning_t t;
    night_get_tuning(&t);
    printf("[night] %lld switching to DAY mode (sensor=%s)\n",
           now_ms(), g_sensor_profile->name);

    ircut_switch_ex(0, 0);

    if (t.transition_ms > 0) usleep((useconds_t)t.transition_ms * 1000);

    int day_fps = g_cfg_fps;
    if (g_isp_profile != 0) {
        if (isp_pipeline_init() != 0)
            fprintf(stderr, "[night] day ISP calibration reload failed\n");
        else {
            /* Same as entering night: the day subfile restores its own
             * readout order, so re-send the requested flip/mirror. */
            isp_flip_mirror_reapply();
            isp_reset_picture_baselines();
            /* Audit B F2: same as entering night — the user's picture
             * controls must survive the reload, not only be reported. */
            control_reapply_picture();
            control_reset_wb_auto();   /* the reloaded calibration carries auto WB */
            g_isp_profile = 0;
        }
    }
    /* After the reload (see set_frame_rate()); also re-sends the AE tuning. */
    int fr = set_frame_rate(day_fps, SENSOR_VTS(day_fps));
    printf("[night] %lld DAY profile %s: isp=%s rate=%d fps vts=%d frame_rate=%s\n",
           now_ms(), g_isp_profile == 0 ? "applied" : "FAILED",
           isp_active_conf_path(), day_fps, SENSOR_VTS(day_fps),
           fr == 0 ? "ok" : "failed");
    apply_gray(0);
    g_night_state = 0;
}

/* -------------------------------------------------------------------------
 * External sensor inputs (modded boards only; unset by default)
 * ------------------------------------------------------------------------- */
static int read_gpio_value(int gpio)
{
    if (gpio < 0) return -1;
    char path[64];
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", gpio);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    char c = 0;
    ssize_t n = read(fd, &c, 1);
    close(fd);
    if (n != 1) return -1;
    return (c == '1') ? 1 : 0;
}

/* SARADC via the IIO sysfs ABI. [UNVERIFIED] on the WS03: the vendor
 * ak_saradc driver was dropped from the compliant image and the on-board
 * photocell is not wired, so this path only exists for a modded board.
 * A missing node returns -1, which the engine turns into its night fail-safe. */
static int read_adc_value(int channel)
{
    if (channel < 0 || channel > 2) return -1;
    char path[96];
    snprintf(path, sizeof(path),
             "/sys/bus/iio/devices/iio:device0/in_voltage%d_raw", channel);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    char buf[16];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    return atoi(buf);
}

/* -------------------------------------------------------------------------
 * Monitor loop
 * ------------------------------------------------------------------------- */
static void push_cfg_if_dirty(void)
{
    if (!g_cfg_dirty) return;
    night_engine_cfg_t c;
    night_tuning_t t;
    night_get_tuning(&t);
    cfg_from_tuning(&t, &c);
    pthread_mutex_lock(&g_engine_lock);
    if (!g_engine_live) {
        night_engine_init(&g_engine, &c, now_ms(), g_night_state);
        g_engine_live = 1;
    } else {
        night_engine_set_cfg(&g_engine, &c);
    }
    pthread_mutex_unlock(&g_engine_lock);
    g_cfg_dirty = 0;
}

/* Called after a step: if the sample set completed, publish the values. */
static void publish_learn(long long now)
{
    if (!g_learn_done && !night_engine_learn_active(&g_engine) &&
        night_engine_learn_count(&g_engine) > 0) {
        int rg = g_engine.cfg.ir_fp_rg_milli;
        int bg = g_engine.cfg.ir_fp_bg_milli;
        pthread_mutex_lock(&g_learn_lock);
        g_learn_rg = rg;
        g_learn_bg = bg;
        g_learn_result = 0;
        g_learn_done = 1;
        pthread_mutex_unlock(&g_learn_lock);
        tuning_from_engine();
        printf("[night] IR fingerprint learned rg=%d bg=%d (%d samples)\n",
               rg, bg, night_engine_learn_count(&g_engine));
    }
    if (night_engine_learn_active(&g_engine) &&
        g_learn_since_ms > 0 && now - g_learn_since_ms > LEARN_TIMEOUT_MS) {
        (void)night_engine_learn_fp_finish(&g_engine, now, NULL, NULL);
        pthread_mutex_lock(&g_learn_lock);
        if (!g_learn_done) {
            g_learn_result = -1;
            g_learn_done = 1;
        }
        pthread_mutex_unlock(&g_learn_lock);
        printf("[night] IR fingerprint learn timed out\n");
    }
}

static void *night_loop(void *arg)
{
    (void)arg;
    long long grace_until  = now_ms() + STARTUP_GRACE_MS;
    long long next_eval_ms = now_ms();

    printf("[night] NV monitor started (tick=%dms, grace=%dms, switch=%s)\n",
           TICK_US / 1000, STARTUP_GRACE_MS,
           night_engine_switch_name(g_tuning.switch_by));

    while (g_night_running) {
        usleep(TICK_US);
        if (!g_night_running) break;

        push_cfg_if_dirty();

        night_tuning_t t;
        night_get_tuning(&t);
        long long now = now_ms();

        int manual = (t.override != NIGHT_MODE_AUTO);

        /* ---- manual override: immediate, no dwell, no lock ---------------- */
        if (manual) {
            int want = 0, with_ir = 0;
            if (t.override == NIGHT_MODE_FORCE_NIGHT)            { want = 1; with_ir = 1; }
            else if (t.override == NIGHT_MODE_FORCE_NIGHT_NO_IR) { want = 1; with_ir = 0; }
            int cur = (g_night_state != 0) ? 1 : 0;
            if (want != cur ||
                (want == 1 && with_ir && g_night_state == 2) ||
                (want == 1 && !with_ir && g_night_state == 1)) {
                if (want) enter_night(with_ir);
                else      enter_day();
                grace_until  = now_ms() + STARTUP_GRACE_MS;
                next_eval_ms = now_ms();
            }
            /* Keep the engine's idea of the state truthful while an override
             * owns the hardware, so telemetry and the flap guard stay sane. */
            pthread_mutex_lock(&g_engine_lock);
            if (g_engine.state != g_night_state)
                night_engine_set_state(&g_engine, g_night_state,
                                       ircut_light_state(), now);
            pthread_mutex_unlock(&g_engine_lock);
        }

        /* ---- gather inputs ------------------------------------------------- */
        night_inputs_t in;
        memset(&in, 0, sizeof(in));
        in.sensor_value = -1;
        in.manual       = manual;

        int      lum = -1;
        uint32_t hw_exp = 0, hw_sgain = 0, hw_isp = 0;
        if (ae_get_last_stats(&lum, &hw_exp, &hw_sgain, &hw_isp) == 0) {
            in.have_ae  = 1;
            in.lum      = lum;
            in.hw_exp   = (int)hw_exp;
            in.hw_sgain = (int)hw_sgain;
            in.hw_isp   = (int)hw_isp;
        }

        if (t.switch_by == NIGHT_SWITCH_GPIO)
            in.sensor_value = read_gpio_value(t.sensor_gpio);
        else if (t.switch_by == NIGHT_SWITCH_ADC)
            in.sensor_value = read_adc_value(t.adc_channel);

        int learning = night_engine_learn_active(&g_engine) || g_learn_request;

        in.light_on = ircut_light_state();

        time_t utc = time(NULL);
        struct tm tmv;
        localtime_r(&utc, &tmv);
        in.utc_sec   = (long long)utc;
        in.local_min = tmv.tm_hour * 60 + tmv.tm_min;

        /* ---- start a learn request ---------------------------------------- */
        if (g_learn_request) {
            g_learn_request = 0;
            if (night_engine_learn_fp_begin(&g_engine) == 0) {
                g_learn_since_ms = now;
                printf("[night] learning IR fingerprint (%d samples)\n",
                       NIGHT_LEARN_SAMPLES);
            } else {
                pthread_mutex_lock(&g_learn_lock);
                g_learn_result = -1;
                g_learn_done = 1;
                pthread_mutex_unlock(&g_learn_lock);
            }
        }

        /* ---- evaluate at the monitor period (fast while learning) --------- */
        long long period_ms = learning ? LEARN_TICK_MS
                                       : (long long)t.monitor_delay_s * 1000;
        if (now < next_eval_ms) continue;
        if (now < grace_until && !learning) continue;

        next_eval_ms = now + period_ms;

        /* Audit B F8: AWB is a 9,376-byte ioctl whose only consumer is
         * night_engine_step() on the evaluation tick (1 Hz by default).  It
         * used to run at the 10 Hz monitor rate - 10x the work for the same
         * decision.  Read it here, just before it is used. */
        if (g_night_state != 0 || learning) {
            if (isp_awb_read(&in.awb) != 0) in.awb.valid = 0;
        }

        night_decision_t dec;
        pthread_mutex_lock(&g_engine_lock);
        night_engine_step(&g_engine, &in, now, &dec);
        pthread_mutex_unlock(&g_engine_lock);
        publish_learn(now);

        if (manual) continue;   /* the override above already drove the hardware */

        if (dec.action == NIGHT_DECIDE_NIGHT) {
            printf("[night] auto: NIGHT (reason=0x%x)\n", dec.reason);
            enter_night(dec.with_ir);
        } else if (dec.action == NIGHT_DECIDE_DAY) {
            printf("[night] auto: DAY (reason=0x%x)\n", dec.reason);
            enter_day();
        }
    }

    printf("[night] NV monitor stopped\n");
    return NULL;
}

int night_start(void)
{
    push_cfg_if_dirty();
    g_night_running = 1;
    if (pthread_create(&g_night_tid, NULL, night_loop, NULL) != 0) {
        perror("[night] pthread_create");
        g_night_running = 0;
        return -1;
    }
    g_night_started = 1;
    return 0;
}

void night_stop(void)
{
    if (!g_night_started) return;
    g_night_running = 0;
    pthread_join(g_night_tid, NULL);
    g_night_started = 0;
}

int night_metrics(night_metrics_t *out)
{
    if (!out) return -1;
    pthread_mutex_lock(&g_engine_lock);
    if (!g_engine_live) {
        night_engine_cfg_t c;
        night_tuning_t t;
        night_get_tuning(&t);
        cfg_from_tuning(&t, &c);
        night_engine_init(&g_engine, &c, now_ms(), g_night_state);
        g_engine_live = 1;
    }
    night_engine_metrics(&g_engine, now_ms(), out);
    pthread_mutex_unlock(&g_engine_lock);

    ircut_stats_t st;
    ircut_get_stats(&st);
    out->ircut_enabled              = st.enabled;
    out->ircut_drives_day_total     = st.drives_day_total;
    out->ircut_drives_night_total   = st.drives_night_total;
    out->ircut_drives_skipped_total = st.drives_skipped_total;
    out->light_enabled              = st.light_enabled;
    out->night_state                = g_night_state;
    return 0;
}

int night_learn_start(void)
{
    if (g_night_state == 0 || !ircut_light_state()) return -1;
    pthread_mutex_lock(&g_engine_lock);
    int busy = night_engine_learn_active(&g_engine);
    pthread_mutex_unlock(&g_engine_lock);
    if (busy) return -2;
    g_learn_done = 0;
    g_learn_result = -1;
    g_learn_rg = 0;
    g_learn_bg = 0;
    g_learn_request = 1;
    return 0;
}

int night_learn_active(void)
{
    pthread_mutex_lock(&g_engine_lock);
    int active = night_engine_learn_active(&g_engine);
    pthread_mutex_unlock(&g_engine_lock);
    return active || g_learn_request;
}

int night_learn_fingerprint(int timeout_ms, int *rg_milli, int *bg_milli)
{
    if (g_night_state == 0 || !ircut_light_state()) return -2;
    if (night_learn_start() != 0) return -2;

    int waited = 0;
    while (!g_learn_done && waited < timeout_ms) {
        usleep(50000);
        waited += 50;
    }
    if (!g_learn_done) {
        g_learn_request = 0;
        return -3;
    }
    if (g_learn_result != 0) return -1;
    if (rg_milli) *rg_milli = g_learn_rg;
    if (bg_milli) *bg_milli = g_learn_bg;
    return 0;
}
