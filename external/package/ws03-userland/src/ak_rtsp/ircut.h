#pragma once
/* WS03 IR-cut filter + IR LED ring (GPIO 17/18 latch, GPIO 56 illuminator).
 *
 * Counters are cheap wear/liveness telemetry for the NV baseline:
 *   drives_day_total / drives_night_total — every real solenoid pulse
 *   drives_skipped_total                  — requested position already held
 * (after the startup day sync), so a request that would only buzz the latch
 * is not sent. Reads are lock-free: one writer (the night thread), several
 * readers (control.c telemetry).
 *
 * ircut_toggle_filter() / ircut_toggle_light() are MANUAL only (the /night/ircut
 * and /night/light commands). The automatic policy never calls them: it goes
 * through ircut_switch_ex(), which is the only automatic path, and that path
 * can turn the IR LED on but is never asked to turn it off to measure light.
 */

typedef enum {
    IR_LED_AUTO = 0,
    IR_LED_ON   = 1,
    IR_LED_OFF  = 2,
} ir_led_mode_t;

typedef struct {
    unsigned long drives_day_total;
    unsigned long drives_night_total;
    unsigned long drives_skipped_total;
    int           enabled;        /* 1 = night (filter out), 0 = day (filter in) */
    int           light_enabled;  /* 1 = IR LED ring on                          */
} ircut_stats_t;

int  ircut_init(void);
void ircut_shutdown(void);
void ircut_switch(int night);
void ircut_switch_ex(int night, int want_ir_led);
void ircut_set_ir_led_mode(ir_led_mode_t mode);
ir_led_mode_t ircut_get_ir_led_mode(void);

void ircut_get_stats(ircut_stats_t *out);
int  ircut_filter_state(void);   /* 0 day, 1 night (known physical position) */
int  ircut_light_state(void);    /* 0 off, 1 on                              */

/* Manual only (NIGHT ircut / NIGHT light, /night/ircut, /night/light). */
int  ircut_toggle_filter(void);  /* returns the new filter state */
int  ircut_toggle_light(void);   /* returns the new LED state    */
