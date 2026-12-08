#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include "ircut.h"

/* WS03 wiring: Night pulse = GPIO 17 (~300ms), Day pulse = GPIO 18 (~300ms), IR LED = GPIO 56. */
#define IRCUT_GPIO_NIGHT    17
#define IRCUT_GPIO_DAY      18
#define IR_LED_GPIO         56
#define IRCUT_PULSE_US      300000

static volatile ir_led_mode_t  g_ir_led_mode = IR_LED_AUTO;
static volatile int            g_last_want_ir = 0;
static int                     g_ircut_inited = 0;
static int                     g_ircut_synced = 0;   /* startup day sync done   */

/* Telemetry: written by the night thread only, read lock-free by control.c. */
static volatile unsigned long  g_drives_day     = 0;
static volatile unsigned long  g_drives_night   = 0;
static volatile unsigned long  g_drives_skipped = 0;
static volatile int            g_filter_enabled = 0;   /* 1 = night position  */
static volatile int            g_light_enabled  = 0;   /* 1 = IR ring on      */

#ifdef IRCUT_HOST_TEST
/* -------------------------------------------------------------------------
 * Host test build (stage6d_fixtures): the GPIO layer records instead of
 * writing sysfs and the latch pulse does not sleep, so the counters and the
 * "never turn the lamp off automatically" property can be unit-tested.
 * ------------------------------------------------------------------------- */
int ircut_host_gpio[64];

static void gpio_export(int gpio) { (void)gpio; }
static void gpio_direction_out(int gpio, int initial)
{
    if (gpio >= 0 && gpio < 64) ircut_host_gpio[gpio] = initial ? 1 : 0;
}
static void gpio_set(int gpio, int value)
{
    if (gpio >= 0 && gpio < 64) ircut_host_gpio[gpio] = value ? 1 : 0;
}
static void ircut_pulse_sleep(void) { }
#define IRCUT_HAVE_RESET_FLAG 0
#else
/* -------------------------------------------------------------------------
 * Target build
 * ------------------------------------------------------------------------- */
static void gpio_write_file(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        fprintf(stderr, "[ircut] open %s: %s\n", path, strerror(errno));
        return;
    }
    if (write(fd, val, strlen(val)) < 0)
        fprintf(stderr, "[ircut] write %s: %s\n", path, strerror(errno));
    close(fd);
}

static void gpio_export(int gpio)
{
    char path[64];
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/direction", gpio);
    if (access(path, F_OK) == 0) return;
    char num[8];
    snprintf(num, sizeof(num), "%d", gpio);
    gpio_write_file("/sys/class/gpio/export", num);
    usleep(10000);
}

static void gpio_direction_out(int gpio, int initial)
{
    char path[64];
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/direction", gpio);
    gpio_write_file(path, initial ? "high" : "low");
}

static void gpio_set(int gpio, int value)
{
    char path[64];
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", gpio);
    gpio_write_file(path, value ? "1" : "0");
}
static void ircut_pulse_sleep(void) { usleep(IRCUT_PULSE_US); }
#endif

static void apply_ir_led(void)
{
    int on = 0;
    if (g_ir_led_mode == IR_LED_ON)       on = 1;
    else if (g_ir_led_mode == IR_LED_OFF) on = 0;
    else                                  on = g_last_want_ir ? 1 : 0;
    gpio_set(IR_LED_GPIO, on);
    g_light_enabled = on;
}

static void ircut_set_state(int night)
{
    int pin = night ? IRCUT_GPIO_NIGHT : IRCUT_GPIO_DAY;
    gpio_set(night ? IRCUT_GPIO_DAY : IRCUT_GPIO_NIGHT, 0);
    gpio_set(pin, 1);
    ircut_pulse_sleep();
    gpio_set(pin, 0);
#ifndef IRCUT_HOST_TEST
    usleep(100000);
#endif
    g_filter_enabled = night ? 1 : 0;
    if (night) g_drives_night++;
    else       g_drives_day++;
}

int ircut_init(void)
{
    gpio_export(IRCUT_GPIO_NIGHT);
    gpio_direction_out(IRCUT_GPIO_NIGHT, 0);

    gpio_export(IRCUT_GPIO_DAY);
    gpio_direction_out(IRCUT_GPIO_DAY, 0);

    gpio_export(IR_LED_GPIO);
    gpio_direction_out(IR_LED_GPIO, 0);

#ifndef IRCUT_HOST_TEST
    usleep(100000);
#endif

#if IRCUT_HAVE_RESET_FLAG
    int first_boot = (access("/tmp/ircut_has_reset_flag", F_OK) != 0);
#else
    int first_boot = 0;
#endif
    if (first_boot) {
        printf("[ak_rtsp] ircut: reset pulse — night\n");
        ircut_set_state(1);
#ifndef IRCUT_HOST_TEST
        usleep(50000);
#endif
        printf("[ak_rtsp] ircut: reset pulse — day\n");
        ircut_set_state(0);
#if IRCUT_HAVE_RESET_FLAG
        FILE *f = fopen("/tmp/ircut_has_reset_flag", "w");
        if (f) fclose(f);
#endif
    } else {
        /* Restart (including after a crash while in night mode): the filter is a
         * latching part, so it can still be on the night position. Always pulse
         * DAY once so the hardware matches g_filter_enabled = 0 (day). */
        printf("[ak_rtsp] ircut: startup sync — day\n");
        ircut_set_state(0);
    }

    g_last_want_ir = 0;
    apply_ir_led();
    g_ircut_inited = 1;
    g_ircut_synced = 1;
    printf("[ak_rtsp] ircut: init done — day mode, IR LED off\n");
    return 0;
}

void ircut_shutdown(void)
{
    if (!g_ircut_inited) return;
    g_last_want_ir = 0;
    gpio_set(IR_LED_GPIO, 0);
    g_light_enabled = 0;
    printf("[ak_rtsp] ircut: shutdown — IR LED off\n");
}

void ircut_switch_ex(int night, int want_ir_led)
{
    int want = night ? 1 : 0;

    /* Skip a pulse that would only buzz a latching part it is already on.
     * Only after the startup sync, so the first request always lands. */
    if (g_ircut_inited && g_ircut_synced && want == g_filter_enabled) {
        g_drives_skipped++;
    } else {
        ircut_set_state(want);
    }

    g_last_want_ir = want_ir_led ? 1 : 0;
    apply_ir_led();
    printf("[ak_rtsp] ircut: switched to %s mode (want_ir=%d, override=%d)\n",
           night ? "NIGHT" : "DAY", g_last_want_ir, (int)g_ir_led_mode);
}

void ircut_switch(int night)
{
    ircut_switch_ex(night, night);
}

void ircut_set_ir_led_mode(ir_led_mode_t mode)
{
    g_ir_led_mode = mode;
    apply_ir_led();
}

ir_led_mode_t ircut_get_ir_led_mode(void)
{
    return g_ir_led_mode;
}

void ircut_get_stats(ircut_stats_t *out)
{
    if (!out) return;
    out->drives_day_total     = g_drives_day;
    out->drives_night_total   = g_drives_night;
    out->drives_skipped_total = g_drives_skipped;
    out->enabled              = g_filter_enabled;
    out->light_enabled        = g_light_enabled;
}

int ircut_filter_state(void) { return g_filter_enabled; }
int ircut_light_state(void)  { return g_light_enabled; }

/* Manual control only — never called from the automatic night policy. */
int ircut_toggle_filter(void)
{
    int next = g_filter_enabled ? 0 : 1;
    ircut_set_state(next);
    return next;
}

int ircut_toggle_light(void)
{
    int next = g_light_enabled ? 0 : 1;
    gpio_set(IR_LED_GPIO, next);
    g_light_enabled = next;
    printf("[ak_rtsp] ircut: manual IR LED %s\n", next ? "on" : "off");
    return next;
}
