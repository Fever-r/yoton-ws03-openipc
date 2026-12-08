#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#include "ae.h"
#include "night.h"
#include "ircut.h"
#include "isp.h"
#include "vi.h"
#include "audio.h"
#include "rtsp.h"
#include "ak_rtsp.h"
#include "control.h"

#define CONTROL_PORT 8091

static volatile int    g_control_running;
static pthread_t       g_control_tid;
static pthread_t       g_log_tid;
/* Join only a thread pthread_create actually started. main ignores a
 * control_start failure today only if we forget to check it; a zero tid
 * join is a SIGSEGV on musl, same as night_stop/ae_stop. */
static int             g_control_started;
static int             g_server_fd = -1;

static pthread_mutex_t g_client_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_client_fd = -1;

static int             g_orig_stdout = -1;
static int             g_log_pipe_r  = -1;

/* Reported (active) saturation.  Never read this as "what the user asked
 * for": night.c's colour-to-gray mode temporarily forces -50, and the user's
 * value has to survive that (overhaul ov2: apply_gray() used to overwrite it
 * with 0 on entering day, silently erasing the slider). */
static int g_isp_saturation = 0;
static int g_user_saturation = 0;   /* last value the user SET              */
static int g_gray_active     = 0;   /* 1 = temporary -50 override in place  */
static int g_isp_contrast    = 0;
static int g_isp_brightness = 0;
static int g_isp_sharpness  = 0;
static int g_isp_flip       = 0;
static int g_isp_mirror     = 0;

static volatile int g_wb_manual = 0;
static uint16_t g_wb_rgain  = 460;
static uint16_t g_wb_ggain  = 256;
static uint16_t g_wb_bgain  = 504;

static void *log_pump(void *arg)
{
    (void)arg;
    char   raw[512];
    char   line[1024];
    size_t line_len = 0;

    for (;;) {
        ssize_t n = read(g_log_pipe_r, raw, sizeof(raw));
        if (n <= 0) break;

        (void)write(g_orig_stdout, raw, (size_t)n);

        for (ssize_t i = 0; i < n; i++) {
            char c = raw[i];
            if (c == '\n') {
                line[line_len] = '\0';
                pthread_mutex_lock(&g_client_lock);
                if (g_client_fd >= 0)
                    dprintf(g_client_fd, "LOG %s\n", line);
                pthread_mutex_unlock(&g_client_lock);
                line_len = 0;
            } else if (line_len < sizeof(line) - 1) {
                line[line_len++] = c;
            }
        }
    }
    return NULL;
}

/* ---------------------------------------------------------------------------
 * One buffered reply per command (Audit B F3/F4).
 *
 * Every reply() used to be its own write(): LIST is ~85 lines, i.e. 85
 * syscalls and 85 wakeups of the CGI that asked for it — a measurable slice
 * of the 546 ms status poll.  Output now goes into this buffer and is
 * flushed once when the command finishes.  LIST_JSON (below) builds the same
 * key/value set as one JSON object in the same single write.
 * ------------------------------------------------------------------------- */
#define COUT_CAP 8192
static char   g_out[COUT_CAP];
static size_t g_out_used;

static void out_flush(int fd)
{
    if (g_out_used == 0) return;
    size_t off = 0;
    pthread_mutex_lock(&g_client_lock);
    while (off < g_out_used) {
        ssize_t n = write(fd, g_out + off, g_out_used - off);
        if (n > 0) { off += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        break;                       /* SO_SNDTIMEO: give up on a dead client */
    }
    pthread_mutex_unlock(&g_client_lock);
    g_out_used = 0;
}

static void out_str(int fd, const char *s, size_t n)
{
    if (n == 0) return;
    if (n > COUT_CAP) n = COUT_CAP;
    if (g_out_used + n > COUT_CAP) out_flush(fd);
    if (n > COUT_CAP - g_out_used) n = COUT_CAP - g_out_used;
    memcpy(g_out + g_out_used, s, n);
    g_out_used += n;
}

static void reply(int fd, const char *fmt, ...)
{
    char buf[384];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n > sizeof(buf) - 2) n = (int)(sizeof(buf) - 2);
    buf[n++] = '\n';
    out_str(fd, buf, (size_t)n);
}

/* ---- key/value emitter shared by LIST (text) and LIST_JSON (JSON) -------- */
static int g_kv_json;
static int g_kv_first;

static const char *json_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (; *in && o + 8 < cap; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c < 0x20)         o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c);
        else                       out[o++] = (char)c;
    }
    out[o] = '\0';
    return out;
}

static void kv_begin(int fd, int json)
{
    g_kv_json  = json;
    g_kv_first = 1;
    if (json) out_str(fd, "{", 1);
}

static void kv_end(int fd, int text_terminator)
{
    if (g_kv_json) out_str(fd, "}\n", 2);
    else if (text_terminator) out_str(fd, ".\n", 2);
    g_kv_json = 0;
}

/* is_number: 1 = JSON number (ints, fixed-point), 0 = JSON string (escaped). */
static void kv_val(int fd, const char *key, const char *val, int is_number)
{
    char esc[192], line[288];
    int n;
    if (g_kv_json) {
        if (!is_number) {
            json_escape(val, esc, sizeof esc);
            val = esc;
        }
        n = snprintf(line, sizeof line, "%s\"%s\":%s%s%s",
                     g_kv_first ? "" : ",", key,
                     is_number ? "" : "\"", val, is_number ? "" : "\"");
    } else {
        n = snprintf(line, sizeof line, "%s=%s\n", key, val);
    }
    if (n < 0) return;
    if ((size_t)n >= sizeof line) n = (int)sizeof(line) - 1;
    out_str(fd, line, (size_t)n);
    g_kv_first = 0;
}

static void kv_num(int fd, const char *key, const char *fmt, ...)
{
    char val[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(val, sizeof val, fmt, ap);
    va_end(ap);
    kv_val(fd, key, val, 1);
}

static void kv_str(int fd, const char *key, const char *val)
{
    kv_val(fd, key, val, 0);
}

/* Fixed-point milli-units: "12.345" in text, 12.345 as a JSON number. */
static void kv_milli(int fd, const char *key, int milli)
{
    int neg = milli < 0;
    int a = neg ? -milli : milli;
    char val[32];
    snprintf(val, sizeof val, "%s%d.%03d", neg ? "-" : "", a / 1000, a % 1000);
    kv_val(fd, key, val, 1);
}

static const char *night_mode_name(night_override_t m)
{
    switch (m) {
    case NIGHT_MODE_FORCE_DAY:         return "day";
    case NIGHT_MODE_FORCE_NIGHT:       return "night";
    case NIGHT_MODE_FORCE_NIGHT_NO_IR: return "night_no_ir";
    default:                           return "auto";
    }
}

static const char *night_state_str(int st)
{
    if (st == 1) return "night";
    if (st == 2) return "night_no_ir";
    return "day";
}

static int night_mode_parse(const char *s, night_override_t *out)
{
    if (!strcmp(s, "auto"))        { *out = NIGHT_MODE_AUTO;              return 0; }
    if (!strcmp(s, "day"))         { *out = NIGHT_MODE_FORCE_DAY;         return 0; }
    if (!strcmp(s, "night"))       { *out = NIGHT_MODE_FORCE_NIGHT;       return 0; }
    if (!strcmp(s, "night_no_ir")) { *out = NIGHT_MODE_FORCE_NIGHT_NO_IR; return 0; }
    return -1;
}

static const char *ir_led_mode_str(ir_led_mode_t m)
{
    if (m == IR_LED_ON)  return "on";
    if (m == IR_LED_OFF) return "off";
    return "auto";
}

static int ir_led_mode_parse(const char *s, ir_led_mode_t *out)
{
    if (!strcmp(s, "auto")) { *out = IR_LED_AUTO; return 0; }
    if (!strcmp(s, "on"))   { *out = IR_LED_ON;   return 0; }
    if (!strcmp(s, "off"))  { *out = IR_LED_OFF;  return 0; }
    return -1;
}

/* -------------------------------------------------------------------------
 * Unified night-vision keys (stage 6d/7b Phase C).
 *
 * One settings contract, both stacks: Majestic nightMode names and meanings,
 * plus the WS03 extras (colour day return, learn IR fingerprint, relative
 * exposure-spent thresholds, flap guard, wear counters, fail-safe).
 * All existing keys above keep their exact old behaviour.
 * ------------------------------------------------------------------------- */

static int parse_milli(const char *s)
{
    /* "0.05" -> 50, "1.011" -> 1011, "50" -> 50 */
    if (strchr(s, '.') != NULL) {
        double d = strtod(s, NULL);
        return (int)(d * 1000.0 + (d >= 0.0 ? 0.5 : -0.5));
    }
    return atoi(s);
}

static int parse_minutes(const char *s)
{
    /* "20:00" -> 1200, "1200" -> 1200 */
    const char *c = strchr(s, ':');
    if (c) return atoi(s) * 60 + atoi(c + 1);
    return atoi(s);
}

static int parse_bool(const char *s)
{
    if (!strcmp(s, "on") || !strcmp(s, "yes") || !strcmp(s, "true")) return 1;
    if (!strcmp(s, "off") || !strcmp(s, "no") || !strcmp(s, "false")) return 0;
    return atoi(s) ? 1 : 0;
}

/* Degrees ("-6", "-6.0", "39.95") -> milli-degrees. */
static int parse_deg_milli(const char *s)
{
    double d = strtod(s, NULL);
    return (int)(d * 1000.0 + (d >= 0.0 ? 0.5 : -0.5));
}

static void reply_milli(int fd, const char *name, int milli)
{
    int neg = milli < 0;
    int a = neg ? -milli : milli;
    reply(fd, "%s=%s%d.%03d", name, neg ? "-" : "", a / 1000, a % 1000);
}

static void reply_hhmm(int fd, const char *name, int minutes)
{
    if (minutes < 0) minutes = 0;
    reply(fd, "%s=%02d:%02d", name, (minutes / 60) % 24, minutes % 60);
}

static void nv_emit(int fd)
{
    night_tuning_t n;
    night_get_tuning(&n);
    night_metrics_t m;
    (void)night_metrics(&m);

    kv_num(fd, "night.enabled",            "%d", n.enabled);
    kv_str(fd, "night.switch_by",          night_engine_switch_name(n.switch_by));
    kv_str(fd, "night.day_source",         night_engine_day_source_name(n.day_source));
    kv_num(fd, "night.exp_pct",            "%d", n.exp_pct);
    kv_num(fd, "night.use_relative_exp",   "%d", n.use_relative_exp);
    kv_num(fd, "night.ae_ceiling",         "%u", (unsigned)n.ae_ceiling);
    kv_num(fd, "night.total_gain_max",     "%u", (unsigned)n.total_gain_max);
    kv_num(fd, "night.starve_lum",         "%d", n.starve_lum);
    kv_num(fd, "night.color_day_pct",      "%d", n.color_day_pct);
    kv_milli(fd, "night.color_block_dist", n.color_block_dist_milli);
    kv_milli(fd, "night.ir_fp_rg",         n.ir_fp_rg_milli);
    kv_milli(fd, "night.ir_fp_bg",         n.ir_fp_bg_milli);
    kv_num(fd, "night.auto_night_delay",   "%d", n.auto_night_delay_s);
    kv_num(fd, "night.auto_day_delay",     "%d", n.auto_day_delay_s);
    kv_num(fd, "night.transition_ms",      "%d", n.transition_ms);
    kv_num(fd, "night.monitor_delay",      "%d", n.monitor_delay_s);
    char hhmm[8];
    snprintf(hhmm, sizeof hhmm, "%02d:%02d", (n.night_from_min / 60) % 24, n.night_from_min % 60);
    kv_str(fd, "night.night_from", hhmm);
    snprintf(hhmm, sizeof hhmm, "%02d:%02d", (n.day_from_min / 60) % 24, n.day_from_min % 60);
    kv_str(fd, "night.day_from", hhmm);
    kv_num(fd, "night.window_minutes",     "%d", n.window_minutes);
    kv_milli(fd, "night.lat",              n.lat_mdeg);
    kv_milli(fd, "night.lon",              n.lon_mdeg);
    kv_milli(fd, "night.sun_night_angle",  n.sun_night_angle_mdeg);
    kv_milli(fd, "night.sun_day_angle",    n.sun_day_angle_mdeg);
    kv_num(fd, "night.sensor_gpio",        "%d", n.sensor_gpio);
    kv_num(fd, "night.sensor_invert",      "%d", n.sensor_invert);
    kv_num(fd, "night.adc_channel",        "%d", n.adc_channel);
    kv_num(fd, "night.min_threshold",      "%d", n.min_threshold);
    kv_num(fd, "night.max_threshold",      "%d", n.max_threshold);
    kv_num(fd, "night.color_to_gray",      "%d", n.color_to_gray);
    kv_str(fd, "night.fail_safe",
           n.fail_safe == NIGHT_FAIL_SAFE_DAY ? "day" : "night");

    /* read-only telemetry */
    kv_num(fd, "night.non_ir_pct",           "%d", m.night_colour_non_ir_pct);
    kv_milli(fd, "night.b9_rg",              m.night_colour_rg_milli);
    kv_milli(fd, "night.b9_bg",              m.night_colour_bg_milli);
    kv_num(fd, "night.b9_dist",              "%d", m.night_colour_dist_milli);
    kv_num(fd, "night.exp_spent_pct",        "%d", m.night_exp_spent_pct);
    kv_num(fd, "night.total_gain",           "%u", (unsigned)m.night_total_gain);
    kv_num(fd, "night.lum",                  "%d", m.night_lum);
    kv_num(fd, "night.flips_1h",             "%d", m.night_flips_1h);
    kv_num(fd, "night.flap_penalty",         "%d", m.night_flap_penalty);
    kv_num(fd, "night.day_raise_pct",       "%d", m.night_day_raise_pct);
    kv_str(fd, "night.source",               night_engine_switch_name(m.night_mode_source));
    kv_num(fd, "night.window_closed",        "%d", m.night_window_closed);
    kv_num(fd, "night.ircut_drives_day",     "%lu", m.ircut_drives_day_total);
    kv_num(fd, "night.ircut_drives_night",   "%lu", m.ircut_drives_night_total);
    kv_num(fd, "night.ircut_drives_skipped", "%lu", m.ircut_drives_skipped_total);
    kv_num(fd, "night.probe_verdict",        "%d", m.night_probe_verdict);
    kv_num(fd, "night.auto_pending",         "%d", m.night_auto_pending);
    kv_num(fd, "night.auto_dwell",           "%d", m.night_auto_dwell_seconds);
    kv_num(fd, "night.auto_streak",          "%d", m.night_auto_streak_seconds);
    kv_num(fd, "night.failsafe_total",       "%lu", m.night_failsafe_total);
    kv_num(fd, "night.fingerprint_age",      "%d", m.night_fingerprint_age_seconds);
    kv_num(fd, "night.sun_elevation",        "%d", m.night_sun_elevation_mdeg);
    kv_num(fd, "night.since_transition",     "%d", m.night_since_last_transition_seconds);
    kv_num(fd, "night.transitions_day",      "%lu", m.night_transitions_day_total);
    kv_num(fd, "night.transitions_night",    "%lu", m.night_transitions_night_total);
}

/* Returns 1 when the param was handled. */
static int nv_get(int fd, const char *param)
{
    night_tuning_t n;
    night_get_tuning(&n);
    night_metrics_t m;
    (void)night_metrics(&m);

    if      (!strcmp(param, "night.enabled"))            reply(fd, "night.enabled=%d", n.enabled);
    else if (!strcmp(param, "night.switch_by"))          reply(fd, "night.switch_by=%s", night_engine_switch_name(n.switch_by));
    else if (!strcmp(param, "night.day_source"))         reply(fd, "night.day_source=%s", night_engine_day_source_name(n.day_source));
    else if (!strcmp(param, "night.exp_pct"))            reply(fd, "night.exp_pct=%d", n.exp_pct);
    else if (!strcmp(param, "night.use_relative_exp"))   reply(fd, "night.use_relative_exp=%d", n.use_relative_exp);
    else if (!strcmp(param, "night.ae_ceiling"))         reply(fd, "night.ae_ceiling=%u", (unsigned)n.ae_ceiling);
    else if (!strcmp(param, "night.total_gain_max"))     reply(fd, "night.total_gain_max=%u", (unsigned)n.total_gain_max);
    else if (!strcmp(param, "night.starve_lum"))         reply(fd, "night.starve_lum=%d", n.starve_lum);
    else if (!strcmp(param, "night.color_day_pct"))      reply(fd, "night.color_day_pct=%d", n.color_day_pct);
    else if (!strcmp(param, "night.color_block_dist"))   reply_milli(fd, "night.color_block_dist", n.color_block_dist_milli);
    else if (!strcmp(param, "night.ir_fp_rg"))           reply_milli(fd, "night.ir_fp_rg", n.ir_fp_rg_milli);
    else if (!strcmp(param, "night.ir_fp_bg"))           reply_milli(fd, "night.ir_fp_bg", n.ir_fp_bg_milli);
    else if (!strcmp(param, "night.auto_night_delay"))   reply(fd, "night.auto_night_delay=%d", n.auto_night_delay_s);
    else if (!strcmp(param, "night.auto_day_delay"))     reply(fd, "night.auto_day_delay=%d", n.auto_day_delay_s);
    else if (!strcmp(param, "night.transition_ms"))      reply(fd, "night.transition_ms=%d", n.transition_ms);
    else if (!strcmp(param, "night.monitor_delay"))      reply(fd, "night.monitor_delay=%d", n.monitor_delay_s);
    else if (!strcmp(param, "night.night_from"))         reply_hhmm(fd, "night.night_from", n.night_from_min);
    else if (!strcmp(param, "night.day_from"))           reply_hhmm(fd, "night.day_from", n.day_from_min);
    else if (!strcmp(param, "night.window_minutes"))     reply(fd, "night.window_minutes=%d", n.window_minutes);
    else if (!strcmp(param, "night.lat"))                reply_milli(fd, "night.lat", n.lat_mdeg);
    else if (!strcmp(param, "night.lon"))                reply_milli(fd, "night.lon", n.lon_mdeg);
    else if (!strcmp(param, "night.sun_night_angle"))    reply_milli(fd, "night.sun_night_angle", n.sun_night_angle_mdeg);
    else if (!strcmp(param, "night.sun_day_angle"))      reply_milli(fd, "night.sun_day_angle", n.sun_day_angle_mdeg);
    else if (!strcmp(param, "night.sensor_gpio"))        reply(fd, "night.sensor_gpio=%d", n.sensor_gpio);
    else if (!strcmp(param, "night.sensor_invert"))      reply(fd, "night.sensor_invert=%d", n.sensor_invert);
    else if (!strcmp(param, "night.adc_channel"))        reply(fd, "night.adc_channel=%d", n.adc_channel);
    else if (!strcmp(param, "night.min_threshold"))      reply(fd, "night.min_threshold=%d", n.min_threshold);
    else if (!strcmp(param, "night.max_threshold"))      reply(fd, "night.max_threshold=%d", n.max_threshold);
    else if (!strcmp(param, "night.color_to_gray"))      reply(fd, "night.color_to_gray=%d", n.color_to_gray);
    else if (!strcmp(param, "night.fail_safe"))          reply(fd, "night.fail_safe=%s", n.fail_safe == NIGHT_FAIL_SAFE_DAY ? "day" : "night");

    /* telemetry (read-only) */
    else if (!strcmp(param, "night.non_ir_pct"))         reply(fd, "night.non_ir_pct=%d", m.night_colour_non_ir_pct);
    else if (!strcmp(param, "night.b9_rg"))              reply_milli(fd, "night.b9_rg", m.night_colour_rg_milli);
    else if (!strcmp(param, "night.b9_bg"))              reply_milli(fd, "night.b9_bg", m.night_colour_bg_milli);
    else if (!strcmp(param, "night.b9_dist"))            reply(fd, "night.b9_dist=%d", m.night_colour_dist_milli);
    else if (!strcmp(param, "night.exp_spent_pct"))      reply(fd, "night.exp_spent_pct=%d", m.night_exp_spent_pct);
    else if (!strcmp(param, "night.total_gain"))         reply(fd, "night.total_gain=%u", (unsigned)m.night_total_gain);
    else if (!strcmp(param, "night.lum"))                reply(fd, "night.lum=%d", m.night_lum);
    else if (!strcmp(param, "night.flips_1h"))           reply(fd, "night.flips_1h=%d", m.night_flips_1h);
    else if (!strcmp(param, "night.flap_penalty"))       reply(fd, "night.flap_penalty=%d", m.night_flap_penalty);
    else if (!strcmp(param, "night.day_raise_pct"))     reply(fd, "night.day_raise_pct=%d", m.night_day_raise_pct);
    else if (!strcmp(param, "night.source"))             reply(fd, "night.source=%s", night_engine_switch_name(m.night_mode_source));
    else if (!strcmp(param, "night.window_closed"))      reply(fd, "night.window_closed=%d", m.night_window_closed);
    else if (!strcmp(param, "night.ircut_drives_day"))   reply(fd, "night.ircut_drives_day=%lu", m.ircut_drives_day_total);
    else if (!strcmp(param, "night.ircut_drives_night")) reply(fd, "night.ircut_drives_night=%lu", m.ircut_drives_night_total);
    else if (!strcmp(param, "night.ircut_drives_skipped")) reply(fd, "night.ircut_drives_skipped=%lu", m.ircut_drives_skipped_total);
    else if (!strcmp(param, "night.probe_verdict"))      reply(fd, "night.probe_verdict=%d", m.night_probe_verdict);
    else if (!strcmp(param, "night.auto_pending"))       reply(fd, "night.auto_pending=%d", m.night_auto_pending);
    else if (!strcmp(param, "night.auto_dwell"))         reply(fd, "night.auto_dwell=%d", m.night_auto_dwell_seconds);
    else if (!strcmp(param, "night.auto_streak"))        reply(fd, "night.auto_streak=%d", m.night_auto_streak_seconds);
    else if (!strcmp(param, "night.failsafe_total"))     reply(fd, "night.failsafe_total=%lu", m.night_failsafe_total);
    else if (!strcmp(param, "night.fingerprint_age"))    reply(fd, "night.fingerprint_age=%d", m.night_fingerprint_age_seconds);
    else if (!strcmp(param, "night.sun_elevation"))      reply(fd, "night.sun_elevation=%d", m.night_sun_elevation_mdeg);
    else if (!strcmp(param, "night.since_transition"))   reply(fd, "night.since_transition=%d", m.night_since_last_transition_seconds);
    else if (!strcmp(param, "night.transitions_day"))    reply(fd, "night.transitions_day=%lu", m.night_transitions_day_total);
    else if (!strcmp(param, "night.transitions_night"))  reply(fd, "night.transitions_night=%lu", m.night_transitions_night_total);
    else return 0;

    return 1;
}

/* Returns 1 when the param was handled. */
static int nv_set(int fd, const char *param, const char *value)
{
    night_tuning_t n;
    night_get_tuning(&n);

    if (!strcmp(param, "night.enabled")) {
        n.enabled = parse_bool(value);
        night_set_tuning(&n);
        reply(fd, "OK night.enabled=%d", n.enabled);
    } else if (!strcmp(param, "night.switch_by")) {
        int v = night_engine_name_to_switch(value);
        if (v < 0) { reply(fd, "ERR night.switch_by want manual|gpio|gain|adc|picture|sun|clock|picture_near_sun|picture_near_clock"); return 1; }
        n.switch_by = v;
        night_set_tuning(&n);
        reply(fd, "OK night.switch_by=%s", night_engine_switch_name(v));
    } else if (!strcmp(param, "night.day_source")) {
        int v = night_engine_name_to_day_source(value);
        if (v < 0) { reply(fd, "ERR night.day_source want color|color_or_exp|exp"); return 1; }
        n.day_source = v;
        night_set_tuning(&n);
        reply(fd, "OK night.day_source=%s", night_engine_day_source_name(v));
    } else if (!strcmp(param, "night.exp_pct")) {
        int v = atoi(value);
        if (v < 1 || v > 100) { reply(fd, "ERR night.exp_pct range [1,100]"); return 1; }
        n.exp_pct = v; night_set_tuning(&n);
        reply(fd, "OK night.exp_pct=%d", v);
    } else if (!strcmp(param, "night.use_relative_exp")) {
        n.use_relative_exp = parse_bool(value); night_set_tuning(&n);
        reply(fd, "OK night.use_relative_exp=%d", n.use_relative_exp);
    } else if (!strcmp(param, "night.ae_ceiling")) {
        int v = atoi(value);
        if (v < 1 || v > 1000000) { reply(fd, "ERR night.ae_ceiling range [1,1000000]"); return 1; }
        n.ae_ceiling = (uint32_t)v; night_set_tuning(&n);
        reply(fd, "OK night.ae_ceiling=%u", (unsigned)n.ae_ceiling);
    } else if (!strcmp(param, "night.total_gain_max")) {
        long v = strtol(value, NULL, 10);
        if (v < 0 || v > (long)NIGHT_TOTAL_GAIN_LIMIT) {
            reply(fd, "ERR night.total_gain_max range [0,%u] (256 = 1x, 0 = legacy rules)",
                  (unsigned)NIGHT_TOTAL_GAIN_LIMIT);
            return 1;
        }
        n.total_gain_max = (uint32_t)v; night_set_tuning(&n);
        reply(fd, "OK night.total_gain_max=%u", (unsigned)n.total_gain_max);
    } else if (!strcmp(param, "night.starve_lum")) {
        int v = atoi(value);
        if (v < 0 || v > 255) { reply(fd, "ERR night.starve_lum range [0,255]"); return 1; }
        n.starve_lum = v; night_set_tuning(&n);
        reply(fd, "OK night.starve_lum=%d", v);
    } else if (!strcmp(param, "night.color_day_pct")) {
        int v = atoi(value);
        if (v < 0 || v > 100) { reply(fd, "ERR night.color_day_pct range [0,100]"); return 1; }
        n.color_day_pct = v; night_set_tuning(&n);
        reply(fd, "OK night.color_day_pct=%d", v);
    } else if (!strcmp(param, "night.color_block_dist")) {
        int v = parse_milli(value);
        if (v < 0 || v > 1000) { reply(fd, "ERR night.color_block_dist range [0,1.000]"); return 1; }
        n.color_block_dist_milli = v; night_set_tuning(&n);
        reply_milli(fd, "OK night.color_block_dist", v);
    } else if (!strcmp(param, "night.ir_fp_rg") || !strcmp(param, "night.ir_fp_bg")) {
        int v = parse_milli(value);
        if (v < 1 || v > 4000) { reply(fd, "ERR %s range [0.001,4.000]", param); return 1; }
        if (!strcmp(param, "night.ir_fp_rg")) n.ir_fp_rg_milli = v;
        else                                  n.ir_fp_bg_milli = v;
        night_set_tuning(&n);
        if (!strcmp(param, "night.ir_fp_rg"))
            reply_milli(fd, "OK night.ir_fp_rg", v);
        else
            reply_milli(fd, "OK night.ir_fp_bg", v);
    } else if (!strcmp(param, "night.auto_night_delay") || !strcmp(param, "night.auto_day_delay")) {
        int v = atoi(value);
        if (v < 0 || v > 86400) { reply(fd, "ERR %s range [0,86400] s", param); return 1; }
        if (!strcmp(param, "night.auto_night_delay")) n.auto_night_delay_s = v;
        else                                          n.auto_day_delay_s = v;
        n.use_confirm_samples = 0;      /* generic timing wins over the legacy form */
        night_set_tuning(&n);
        reply(fd, "OK %s=%d", param, v);
    } else if (!strcmp(param, "night.transition_ms")) {
        int v = atoi(value);
        if (v < 0 || v > 5000) { reply(fd, "ERR night.transition_ms range [0,5000]"); return 1; }
        n.transition_ms = v; night_set_tuning(&n);
        reply(fd, "OK night.transition_ms=%d", v);
    } else if (!strcmp(param, "night.monitor_delay")) {
        int v = atoi(value);
        if (v < 1 || v > 3600) { reply(fd, "ERR night.monitor_delay range [1,3600] s"); return 1; }
        n.monitor_delay_s = v; night_set_tuning(&n);
        reply(fd, "OK night.monitor_delay=%d", v);
    } else if (!strcmp(param, "night.night_from") || !strcmp(param, "night.day_from")) {
        int v = parse_minutes(value);
        if (v < 0 || v > 1439) { reply(fd, "ERR %s want HH:MM", param); return 1; }
        if (!strcmp(param, "night.night_from")) n.night_from_min = v;
        else                                    n.day_from_min = v;
        night_set_tuning(&n);
        if (!strcmp(param, "night.night_from")) reply_hhmm(fd, "OK night.night_from", v);
        else                                    reply_hhmm(fd, "OK night.day_from", v);
    } else if (!strcmp(param, "night.window_minutes")) {
        int v = atoi(value);
        if (v < 0 || v > 720) { reply(fd, "ERR night.window_minutes range [0,720]"); return 1; }
        n.window_minutes = v; night_set_tuning(&n);
        reply(fd, "OK night.window_minutes=%d", v);
    } else if (!strcmp(param, "night.lat") || !strcmp(param, "night.lon")) {
        int v = parse_deg_milli(value);
        int lim = (!strcmp(param, "night.lat")) ? 90000 : 180000;
        if (v < -lim || v > lim) { reply(fd, "ERR %s out of range", param); return 1; }
        if (!strcmp(param, "night.lat")) n.lat_mdeg = v;
        else                             n.lon_mdeg = v;
        night_set_tuning(&n);
        if (!strcmp(param, "night.lat")) reply_milli(fd, "OK night.lat", v);
        else                             reply_milli(fd, "OK night.lon", v);
    } else if (!strcmp(param, "night.sun_night_angle") || !strcmp(param, "night.sun_day_angle")) {
        int v = parse_deg_milli(value);
        if (v < -90000 || v > 90000) { reply(fd, "ERR %s out of range", param); return 1; }
        if (!strcmp(param, "night.sun_night_angle")) n.sun_night_angle_mdeg = v;
        else                                         n.sun_day_angle_mdeg = v;
        night_set_tuning(&n);
        if (!strcmp(param, "night.sun_night_angle"))
            reply_milli(fd, "OK night.sun_night_angle", v);
        else
            reply_milli(fd, "OK night.sun_day_angle", v);
    } else if (!strcmp(param, "night.sensor_gpio")) {
        int v = atoi(value);
        if (v < -1 || v > 255) { reply(fd, "ERR night.sensor_gpio range [-1,255]"); return 1; }
        n.sensor_gpio = v; night_set_tuning(&n);
        reply(fd, "OK night.sensor_gpio=%d", v);
    } else if (!strcmp(param, "night.sensor_invert")) {
        n.sensor_invert = parse_bool(value); night_set_tuning(&n);
        reply(fd, "OK night.sensor_invert=%d", n.sensor_invert);
    } else if (!strcmp(param, "night.adc_channel")) {
        int v = atoi(value);
        if (v < 0 || v > 2) { reply(fd, "ERR night.adc_channel range [0,2]"); return 1; }
        n.adc_channel = v; night_set_tuning(&n);
        reply(fd, "OK night.adc_channel=%d", v);
    } else if (!strcmp(param, "night.min_threshold") || !strcmp(param, "night.max_threshold")) {
        int v = atoi(value);
        if (v < 0 || v > 65535) { reply(fd, "ERR %s range [0,65535]", param); return 1; }
        if (!strcmp(param, "night.min_threshold")) n.min_threshold = v;
        else                                       n.max_threshold = v;
        night_set_tuning(&n);
        reply(fd, "OK %s=%d", param, v);
    } else if (!strcmp(param, "night.color_to_gray")) {
        n.color_to_gray = parse_bool(value); night_set_tuning(&n);
        reply(fd, "OK night.color_to_gray=%d", n.color_to_gray);
    } else if (!strcmp(param, "night.fail_safe")) {
        if (!strcmp(value, "night"))      n.fail_safe = NIGHT_FAIL_SAFE_NIGHT;
        else if (!strcmp(value, "day"))   n.fail_safe = NIGHT_FAIL_SAFE_DAY;
        else { reply(fd, "ERR night.fail_safe want day|night"); return 1; }
        night_set_tuning(&n);
        reply(fd, "OK night.fail_safe=%s", n.fail_safe == NIGHT_FAIL_SAFE_DAY ? "day" : "night");
    } else if (!strncmp(param, "night.", 6)) {
        reply(fd, "ERR read-only or unknown param %s", param);
    } else {
        return 0;
    }
    return 1;
}

/* Prometheus text exposition: name<space>value per line, terminated by "." */
static void metrics_kv(int fd, const char *name, long long value)
{
    reply(fd, "# TYPE %s gauge", name);
    reply(fd, "%s %lld", name, value);
}

static void do_metrics(int fd)
{
    night_metrics_t m;
    (void)night_metrics(&m);

    metrics_kv(fd, "night_enabled",              m.night_enabled);
    metrics_kv(fd, "night_mode_source",          m.night_mode_source);
    metrics_kv(fd, "night_state",                m.night_state);
    metrics_kv(fd, "night_auto_gain_milli",      m.night_auto_gain_milli);
    metrics_kv(fd, "night_day_threshold_milli",  m.night_day_threshold_milli);
    metrics_kv(fd, "night_auto_pending",         m.night_auto_pending);
    metrics_kv(fd, "night_auto_dwell_seconds",   m.night_auto_dwell_seconds);
    metrics_kv(fd, "night_auto_streak_seconds",  m.night_auto_streak_seconds);
    metrics_kv(fd, "night_probe_verdict",        m.night_probe_verdict);
    metrics_kv(fd, "night_days_refused_total",   (long long)m.night_days_refused_total);
    metrics_kv(fd, "night_window_closed",        m.night_window_closed);
    metrics_kv(fd, "night_flips_1h",             m.night_flips_1h);
    metrics_kv(fd, "night_flap_penalty",         m.night_flap_penalty);
    metrics_kv(fd, "night_day_raise_pct",        m.night_day_raise_pct);
    metrics_kv(fd, "night_since_last_transition_seconds", m.night_since_last_transition_seconds);
    metrics_kv(fd, "night_transitions_day_total",   (long long)m.night_transitions_day_total);
    metrics_kv(fd, "night_transitions_night_total", (long long)m.night_transitions_night_total);
    metrics_kv(fd, "ircut_enabled",              m.ircut_enabled);
    metrics_kv(fd, "ircut_drives_day_total",     (long long)m.ircut_drives_day_total);
    metrics_kv(fd, "ircut_drives_night_total",   (long long)m.ircut_drives_night_total);
    metrics_kv(fd, "ircut_drives_skipped_total", (long long)m.ircut_drives_skipped_total);
    metrics_kv(fd, "light_enabled",              m.light_enabled);
    metrics_kv(fd, "night_colour_rg_milli",      m.night_colour_rg_milli);
    metrics_kv(fd, "night_colour_bg_milli",      m.night_colour_bg_milli);
    metrics_kv(fd, "night_colour_non_ir_pct",    m.night_colour_non_ir_pct);
    metrics_kv(fd, "night_colour_dist_milli",    m.night_colour_dist_milli);
    metrics_kv(fd, "night_fingerprint_rg_milli", m.night_fingerprint_rg_milli);
    metrics_kv(fd, "night_fingerprint_bg_milli", m.night_fingerprint_bg_milli);
    metrics_kv(fd, "night_fingerprint_age_seconds", m.night_fingerprint_age_seconds);
    metrics_kv(fd, "night_failsafe_total",       (long long)m.night_failsafe_total);
    metrics_kv(fd, "night_sun_elevation_mdeg",   m.night_sun_elevation_mdeg);
    metrics_kv(fd, "night_exp_spent_pct",        m.night_exp_spent_pct);
    metrics_kv(fd, "night_total_gain",           (long long)m.night_total_gain);
    /* Encoder discontinuities (ov8 soak audit §4); monotonic since start. */
    {
        rtsp_venc_stats_t c0, c1;
        rtsp_get_venc_stats(&c0, &c1);
        metrics_kv(fd, "venc_ch0_seq_gaps", (long long)c0.seq_gaps);
        metrics_kv(fd, "venc_ch1_seq_gaps", (long long)c1.seq_gaps);
        metrics_kv(fd, "venc_ch0_ts_gaps",  (long long)c0.ts_gaps);
        metrics_kv(fd, "venc_ch1_ts_gaps",  (long long)c1.ts_gaps);
        metrics_kv(fd, "venc_ch0_drops",    (long long)c0.silent_drops);
        metrics_kv(fd, "venc_ch1_drops",    (long long)c1.silent_drops);
    }
    reply(fd, ".");
}

/* NIGHT <on|off|toggle|auto|ircut|light|learn|status>
 * Mirrors the WebUI night commands. `learn` samples NIGHT_LEARN_SAMPLES times
 * (~2.5 s) and only ever runs in night mode with the IR LED on: the engine
 * has no way to turn the illuminator off, so this cannot become a probe. */
static void do_night_cmd(int fd, const char *sub)
{
    if (!sub) { reply(fd, "ERR NIGHT requires on|off|toggle|auto|ircut|light|learn|status"); return; }

    if (!strcasecmp(sub, "status")) {
        kv_begin(fd, 0);
        nv_emit(fd);
        kv_end(fd, 1);
        return;
    }

    night_tuning_t n;
    night_get_tuning(&n);

    if (!strcasecmp(sub, "on") || !strcasecmp(sub, "night")) {
        n.override = NIGHT_MODE_FORCE_NIGHT; night_set_tuning(&n);
        reply(fd, "OK night.mode=night");
    } else if (!strcasecmp(sub, "off") || !strcasecmp(sub, "day")) {
        n.override = NIGHT_MODE_FORCE_DAY; night_set_tuning(&n);
        reply(fd, "OK night.mode=day");
    } else if (!strcasecmp(sub, "auto")) {
        n.override = NIGHT_MODE_AUTO; night_set_tuning(&n);
        reply(fd, "OK night.mode=auto");
    } else if (!strcasecmp(sub, "toggle")) {
        n.override = (night_is_night() != 0) ? NIGHT_MODE_FORCE_DAY
                                             : NIGHT_MODE_FORCE_NIGHT;
        night_set_tuning(&n);
        reply(fd, "OK night.mode=%s", n.override == NIGHT_MODE_FORCE_DAY ? "day" : "night");
    } else if (!strcasecmp(sub, "ircut")) {
        reply(fd, "OK ircut=%d", ircut_toggle_filter());
    } else if (!strcasecmp(sub, "light")) {
        reply(fd, "OK light=%d", ircut_toggle_light());
    } else if (!strcasecmp(sub, "learn")) {
        int rg = 0, bg = 0;
        int rc = night_learn_fingerprint(5000, &rg, &bg);
        if (rc == 0)      reply(fd, "OK ir_fp_rg=%d ir_fp_bg=%d", rg, bg);
        else if (rc == -2) reply(fd, "ERR learn needs night mode with IR LED on");
        else if (rc == -3) reply(fd, "ERR learn timeout (no valid AWB samples)");
        else               reply(fd, "ERR learn rejected (no valid AWB samples)");
    } else {
        reply(fd, "ERR unknown NIGHT subcommand %s", sub);
    }
}


static void list_emit(int fd)
{
    ae_tuning_t    a; ae_get_tuning(&a);
    night_tuning_t n; night_get_tuning(&n);
    int            lum = -1;
    uint32_t       hw_exp = 0, hw_sgain = 0, hw_isp = 0;
    (void)ae_get_last_stats(&lum, &hw_exp, &hw_sgain, &hw_isp);

    kv_num(fd, "ae.stable_range",         "%d", a.stable_range);
    kv_num(fd, "ae.hold_range",           "%d", a.hold_range);
    kv_num(fd, "ae.speed",                "%d", a.speed);
    kv_num(fd, "ae.exp_max",              "%d", a.exp_max);
    kv_num(fd, "ae.enabled",              "%d", a.enabled);
    kv_num(fd, "ae.log",                  "%d", a.log_enabled);
    kv_num(fd, "ae.hw_exp",               "%u", (unsigned)hw_exp);
    kv_num(fd, "ae.a_gain",               "%u", (unsigned)hw_exp);
    kv_num(fd, "ae.d_gain",               "%u", (unsigned)hw_sgain);
    kv_num(fd, "ae.isp_d_gain",           "%u", (unsigned)hw_isp);
    kv_num(fd, "ae.total_gain",           "%u",
           (unsigned)(hw_exp ? night_engine_total_gain(hw_exp, hw_sgain, hw_isp) : 0));
    kv_num(fd, "ae.lum",                  "%d", lum);
    kv_str(fd, "wb.mode",                 g_wb_manual ? "manual" : "auto");
    kv_num(fd, "wb.rgain",                "%u", (unsigned)g_wb_rgain);
    kv_num(fd, "wb.ggain",                "%u", (unsigned)g_wb_ggain);
    kv_num(fd, "wb.bgain",                "%u", (unsigned)g_wb_bgain);
    kv_str(fd, "night.mode",              night_mode_name(n.override));
    kv_str(fd, "night.state",             night_state_str(night_is_night()));
    kv_num(fd, "night.trigger_hw_exp",    "%u", n.trigger_hw_exp);
    kv_num(fd, "night.day_hw_exp",        "%u", n.day_hw_exp);
    kv_num(fd, "night.confirm_samples",   "%d", n.confirm_samples);
    kv_num(fd, "night.lock_ms",           "%d", n.lock_ms);
    kv_str(fd, "ir.led",                  ir_led_mode_str(ircut_get_ir_led_mode()));
    kv_num(fd, "isp.saturation",          "%d", g_isp_saturation);
    kv_num(fd, "isp.contrast",            "%d", g_isp_contrast);
    kv_num(fd, "isp.brightness",          "%d", g_isp_brightness);
    kv_str(fd, "rtsp.auth", g_cfg_rtsp_auth ? "on" : "off");
    kv_num(fd, "mains.hz",                "%d", g_mains_hz);
    kv_num(fd, "video.fps",               "%d", video_fps_for_mode(g_cfg_fps, night_is_night()));
    kv_num(fd, "isp.sharpness",           "%d", g_isp_sharpness);
    kv_num(fd, "isp.flip",                "%d", g_isp_flip);
    kv_num(fd, "isp.mirror",              "%d", g_isp_mirror);
    /* Read-only: the active per-sensor row and what the streamer resolved. */
    kv_str(fd, "sensor.name",             g_sensor_profile->name);
    kv_num(fd, "sensor.line_rate",        "%d", g_sensor_line_rate);
    kv_num(fd, "sensor.in_width",         "%d", g_sensor_in_w);
    kv_num(fd, "sensor.in_height",        "%d", g_sensor_in_h);
    kv_str(fd, "sensor.isp_conf",         isp_active_conf_path());
    /* Read-only: encoder discontinuities counted by the frame pump (ov8). */
    {
        rtsp_venc_stats_t c0, c1;
        rtsp_get_venc_stats(&c0, &c1);
        kv_num(fd, "venc.ch0_seq_gaps",   "%u", c0.seq_gaps);
        kv_num(fd, "venc.ch1_seq_gaps",   "%u", c1.seq_gaps);
        kv_num(fd, "venc.ch0_ts_gaps",    "%u", c0.ts_gaps);
        kv_num(fd, "venc.ch1_ts_gaps",    "%u", c1.ts_gaps);
        kv_num(fd, "venc.ch0_drops",      "%u", c0.silent_drops);
        kv_num(fd, "venc.ch1_drops",      "%u", c1.silent_drops);
    }
    /* Read-only: the audio DSP row the active SensorProfile selected. */
    kv_str(fd, "audio.profile",           audio_profile_name());
    kv_str(fd, "audio.codec",             audio_codec_name(audio_get_codec()));
    kv_num(fd, "audio.gain",              "%d", audio_get_gain_db());
    kv_num(fd, "audio.voice_filter",      "%d", audio_get_voice_filter());
    kv_num(fd, "audio.notch",             "%d", audio_get_notch());
    kv_num(fd, "audio.gate_level",        "%d", audio_get_gate_level());
    kv_num(fd, "audio.mic_gain",          "%d", audio_get_mic_gain());
    kv_num(fd, "audio.mute",              "%d", audio_get_mute());
    nv_emit(fd);
}

/* LIST: the historical text form, name=value per line, terminated by ".". */
static void do_list(int fd)
{
    kv_begin(fd, 0);
    list_emit(fd);
    kv_end(fd, 1);
}

/* LIST_JSON: the exact same key/value set as one JSON object line (Audit B
 * F3-side).  Integers and fixed-point numbers stay unquoted, strings are
 * JSON-escaped, and the whole object leaves in one write(). */
static void do_list_json(int fd)
{
    kv_begin(fd, 1);
    list_emit(fd);
    kv_end(fd, 0);
}

static void do_get(int fd, const char *param)
{
    ae_tuning_t    a; ae_get_tuning(&a);
    night_tuning_t n; night_get_tuning(&n);
    int            lum = -1;
    uint32_t       hw_exp = 0, hw_sgain = 0, hw_isp = 0;
    (void)ae_get_last_stats(&lum, &hw_exp, &hw_sgain, &hw_isp);

    if      (!strcmp(param, "ae.stable_range"))       reply(fd, "ae.stable_range=%d", a.stable_range);
    else if (!strcmp(param, "ae.hold_range"))         reply(fd, "ae.hold_range=%d", a.hold_range);
    else if (!strcmp(param, "ae.speed"))              reply(fd, "ae.speed=%d", a.speed);
    else if (!strcmp(param, "ae.exp_max"))            reply(fd, "ae.exp_max=%d", a.exp_max);
    else if (!strcmp(param, "ae.enabled"))            reply(fd, "ae.enabled=%d", a.enabled);
    else if (!strcmp(param, "ae.log"))                reply(fd, "ae.log=%d", a.log_enabled);
    else if (!strcmp(param, "ae.hw_exp") || !strcmp(param, "ae.a_gain"))
                                                      reply(fd, "%s=%u", param, (unsigned)hw_exp);
    else if (!strcmp(param, "ae.d_gain"))             reply(fd, "ae.d_gain=%u", (unsigned)hw_sgain);
    else if (!strcmp(param, "ae.isp_d_gain"))         reply(fd, "ae.isp_d_gain=%u", (unsigned)hw_isp);
    else if (!strcmp(param, "ae.total_gain"))
        reply(fd, "ae.total_gain=%u",
              (unsigned)(hw_exp ? night_engine_total_gain(hw_exp, hw_sgain, hw_isp) : 0));
    else if (!strcmp(param, "ae.lum"))                reply(fd, "ae.lum=%d", lum);
    else if (!strcmp(param, "wb.mode"))               reply(fd, "wb.mode=%s", g_wb_manual ? "manual" : "auto");
    else if (!strcmp(param, "wb.rgain"))              reply(fd, "wb.rgain=%u", (unsigned)g_wb_rgain);
    else if (!strcmp(param, "wb.ggain"))              reply(fd, "wb.ggain=%u", (unsigned)g_wb_ggain);
    else if (!strcmp(param, "wb.bgain"))              reply(fd, "wb.bgain=%u", (unsigned)g_wb_bgain);
    else if (!strcmp(param, "night.mode"))            reply(fd, "night.mode=%s", night_mode_name(n.override));
    else if (!strcmp(param, "night.state"))           reply(fd, "night.state=%s", night_state_str(night_is_night()));
    else if (!strcmp(param, "night.trigger_hw_exp"))  reply(fd, "night.trigger_hw_exp=%u", n.trigger_hw_exp);
    else if (!strcmp(param, "night.day_hw_exp"))      reply(fd, "night.day_hw_exp=%u", n.day_hw_exp);
    else if (!strcmp(param, "night.confirm_samples")) reply(fd, "night.confirm_samples=%d", n.confirm_samples);
    else if (!strcmp(param, "night.lock_ms"))         reply(fd, "night.lock_ms=%d", n.lock_ms);
    else if (!strcmp(param, "ir.led"))                reply(fd, "ir.led=%s", ir_led_mode_str(ircut_get_ir_led_mode()));
    else if (!strcmp(param, "isp.saturation"))        reply(fd, "isp.saturation=%d", g_isp_saturation);
    else if (!strcmp(param, "isp.contrast"))          reply(fd, "isp.contrast=%d", g_isp_contrast);
    else if (!strcmp(param, "isp.brightness"))        reply(fd, "isp.brightness=%d", g_isp_brightness);
    else if (!strcmp(param, "rtsp.auth"))              reply(fd, "rtsp.auth=%s", g_cfg_rtsp_auth ? "on" : "off");
    else if (!strcmp(param, "mains.hz"))               reply(fd, "mains.hz=%d", g_mains_hz);
    else if (!strcmp(param, "video.fps"))              reply(fd, "video.fps=%d", video_fps_for_mode(g_cfg_fps, night_is_night()));
    else if (!strcmp(param, "isp.sharpness"))         reply(fd, "isp.sharpness=%d", g_isp_sharpness);
    else if (!strcmp(param, "isp.flip"))              reply(fd, "isp.flip=%d", g_isp_flip);
    else if (!strcmp(param, "isp.mirror"))            reply(fd, "isp.mirror=%d", g_isp_mirror);
    else if (!strcmp(param, "sensor.name"))           reply(fd, "sensor.name=%s", g_sensor_profile->name);
    else if (!strcmp(param, "sensor.line_rate"))      reply(fd, "sensor.line_rate=%d", g_sensor_line_rate);
    else if (!strcmp(param, "sensor.in_width"))       reply(fd, "sensor.in_width=%d", g_sensor_in_w);
    else if (!strcmp(param, "sensor.in_height"))      reply(fd, "sensor.in_height=%d", g_sensor_in_h);
    else if (!strcmp(param, "sensor.isp_conf"))       reply(fd, "sensor.isp_conf=%s", isp_active_conf_path());
    else if (!strncmp(param, "venc.", 5)) {
        rtsp_venc_stats_t c0, c1;
        rtsp_get_venc_stats(&c0, &c1);
        if      (!strcmp(param, "venc.ch0_seq_gaps")) reply(fd, "venc.ch0_seq_gaps=%u", c0.seq_gaps);
        else if (!strcmp(param, "venc.ch1_seq_gaps")) reply(fd, "venc.ch1_seq_gaps=%u", c1.seq_gaps);
        else if (!strcmp(param, "venc.ch0_ts_gaps"))  reply(fd, "venc.ch0_ts_gaps=%u", c0.ts_gaps);
        else if (!strcmp(param, "venc.ch1_ts_gaps"))  reply(fd, "venc.ch1_ts_gaps=%u", c1.ts_gaps);
        else if (!strcmp(param, "venc.ch0_drops"))    reply(fd, "venc.ch0_drops=%u", c0.silent_drops);
        else if (!strcmp(param, "venc.ch1_drops"))    reply(fd, "venc.ch1_drops=%u", c1.silent_drops);
        else reply(fd, "ERR read-only or unknown param %s", param);
    }
    else if (!strcmp(param, "audio.profile"))         reply(fd, "audio.profile=%s", audio_profile_name());
    else if (!strcmp(param, "audio.codec"))           reply(fd, "audio.codec=%s", audio_codec_name(audio_get_codec()));
    else if (!strcmp(param, "audio.gain"))            reply(fd, "audio.gain=%d", audio_get_gain_db());
    else if (!strcmp(param, "audio.voice_filter"))   reply(fd, "audio.voice_filter=%d", audio_get_voice_filter());
    else if (!strcmp(param, "audio.notch"))          reply(fd, "audio.notch=%d", audio_get_notch());
    else if (!strcmp(param, "audio.gate_level"))     reply(fd, "audio.gate_level=%d", audio_get_gate_level());
    else if (!strcmp(param, "audio.mic_gain"))       reply(fd, "audio.mic_gain=%d", audio_get_mic_gain());
    else if (!strcmp(param, "audio.mute"))            reply(fd, "audio.mute=%d", audio_get_mute());
    else if (nv_get(fd, param))                       { /* handled by nv_get */ }
    else                                              reply(fd, "ERR unknown param %s", param);
}

static void do_set(int fd, const char *param, const char *value)
{
    ae_tuning_t    a; ae_get_tuning(&a);
    night_tuning_t n; night_get_tuning(&n);

    if (!strcmp(param, "ae.stable_range")) {
        a.stable_range = atoi(value); ae_set_tuning(&a);
        reply(fd, "OK ae.stable_range=%d", a.stable_range);
    } else if (!strcmp(param, "ae.hold_range")) {
        a.hold_range = atoi(value); ae_set_tuning(&a);
        reply(fd, "OK ae.hold_range=%d", a.hold_range);
    } else if (!strcmp(param, "ae.speed")) {
        a.speed = atoi(value); ae_set_tuning(&a);
        reply(fd, "OK ae.speed=%d", a.speed);
    } else if (!strcmp(param, "ae.exp_max")) {
        /* Audit B F9: the ceiling has to be one the sensor can honour at the
         * rate it is actually running.  A stale 2,800-line slider value at
         * 30 fps (VTS 1333) made the AE ride the hardware clamp and hunt. */
        int v = atoi(value);
        int fps = isp_get_sensor_fps();
        int lim = (fps > 0 ? SENSOR_VTS(fps)
                           : SENSOR_VTS(video_fps_for_mode(g_cfg_fps, night_is_night())))
                  - SENSOR_EXP_MARGIN;
        if (v < 1) v = 1;
        if (v > lim) v = lim;
        a.exp_max = v; ae_set_tuning(&a);
        reply(fd, "OK ae.exp_max=%d", a.exp_max);
    } else if (!strcmp(param, "ae.enabled")) {
        a.enabled = atoi(value) ? 1 : 0; ae_set_tuning(&a);
        reply(fd, "OK ae.enabled=%d", a.enabled);
    } else if (!strcmp(param, "ae.log")) {
        a.log_enabled = atoi(value) ? 1 : 0; ae_set_log_enabled(a.log_enabled);
        reply(fd, "OK ae.log=%d", a.log_enabled);
    } else if (!strcmp(param, "wb.mode")) {
        if (!strcmp(value, "manual")) {
            g_wb_manual = 1;
            isp_set_wb_manual(g_wb_rgain, g_wb_ggain, g_wb_bgain);
            reply(fd, "OK wb.mode=manual");
        } else if (!strcmp(value, "auto")) {
            g_wb_manual = 0;
            isp_set_wb_auto(night_is_night() != 0);
            reply(fd, "OK wb.mode=auto");
        } else {
            reply(fd, "ERR wb.mode want auto|manual");
        }
    } else if (!strcmp(param, "wb.rgain") || !strcmp(param, "wb.ggain") || !strcmp(param, "wb.bgain")) {
        int g = atoi(value);
        if (g < 64 || g > 2048) { reply(fd, "ERR wb gain range [64,2048]"); return; }
        if (!strcmp(param, "wb.rgain")) g_wb_rgain = (uint16_t)g;
        else if (!strcmp(param, "wb.ggain")) g_wb_ggain = (uint16_t)g;
        else g_wb_bgain = (uint16_t)g;
        if (g_wb_manual) isp_set_wb_manual(g_wb_rgain, g_wb_ggain, g_wb_bgain);
        reply(fd, "OK %s=%d", param, g);
    } else if (!strcmp(param, "night.mode")) {
        night_override_t m;
        if (night_mode_parse(value, &m) != 0) {
            reply(fd, "ERR invalid night.mode %s", value); return;
        }
        n.override = m; night_set_tuning(&n);
        reply(fd, "OK night.mode=%s", night_mode_name(m));
    } else if (!strcmp(param, "night.trigger_hw_exp")) {
        n.trigger_hw_exp = (uint32_t)strtoul(value, NULL, 10); night_set_tuning(&n);
        reply(fd, "OK night.trigger_hw_exp=%u", n.trigger_hw_exp);
    } else if (!strcmp(param, "night.day_hw_exp")) {
        n.day_hw_exp = (uint32_t)strtoul(value, NULL, 10); night_set_tuning(&n);
        reply(fd, "OK night.day_hw_exp=%u", n.day_hw_exp);
    } else if (!strcmp(param, "night.confirm_samples")) {
        /* Legacy form: N samples at the historical 100 ms tick (old night.c poll),
         * applied to both directions exactly as before. The generic
         * night.auto_night_delay / night.auto_day_delay restore seconds. */
        n.confirm_samples = atoi(value);
        n.use_confirm_samples = 1;
        night_set_tuning(&n);
        reply(fd, "OK night.confirm_samples=%d", n.confirm_samples);
    } else if (!strcmp(param, "night.lock_ms")) {
        n.lock_ms = atoi(value); night_set_tuning(&n);
        reply(fd, "OK night.lock_ms=%d", n.lock_ms);
    } else if (!strcmp(param, "ir.led")) {
        ir_led_mode_t m;
        if (ir_led_mode_parse(value, &m) != 0) { reply(fd, "ERR ir.led want auto|on|off"); return; }
        ircut_set_ir_led_mode(m);
        reply(fd, "OK ir.led=%s", ir_led_mode_str(m));
    } else if (!strcmp(param, "isp.saturation")) {
        int v = atoi(value);
        if (v < -50 || v > 50) { reply(fd, "ERR isp.saturation"); return; }
        /* Remember what the user asked for, but keep gray mode intact: while
         * night.color_to_gray is active the ISP must stay at -50. */
        g_user_saturation = v;
        int applied = g_gray_active ? -50 : v;
        if (isp_set_saturation(applied) != 0) { reply(fd, "ERR isp.saturation"); return; }
        g_isp_saturation = applied;
        reply(fd, "OK isp.saturation=%d", applied);
    } else if (!strcmp(param, "isp.contrast")) {
        int v = atoi(value);
        if (v < -50 || v > 50 || isp_set_contrast(v) != 0) { reply(fd, "ERR isp.contrast"); return; }
        g_isp_contrast = v; reply(fd, "OK isp.contrast=%d", v);
    } else if (!strcmp(param, "isp.brightness")) {
        int v = atoi(value);
        if (v < -50 || v > 50 || isp_set_brightness(v) != 0) { reply(fd, "ERR isp.brightness"); return; }
        g_isp_brightness = v; reply(fd, "OK isp.brightness=%d", v);
    } else if (!strcmp(param, "isp.sharpness")) {
        int v = atoi(value);
        if (v < -50 || v > 50 || isp_set_sharpness(v) != 0) { reply(fd, "ERR isp.sharpness"); return; }
        g_isp_sharpness = v; reply(fd, "OK isp.sharpness=%d", v);
    } else if (!strcmp(param, "isp.flip")) {
        int v = atoi(value) ? 1 : 0;
        if (isp_set_flip_mirror(v, g_isp_mirror) != 0) { reply(fd, "ERR isp.flip failed"); return; }
        g_isp_flip = v; reply(fd, "OK isp.flip=%d", v);
    } else if (!strcmp(param, "isp.mirror")) {
        int v = atoi(value) ? 1 : 0;
        if (isp_set_flip_mirror(g_isp_flip, v) != 0) { reply(fd, "ERR isp.mirror failed"); return; }
        g_isp_mirror = v; reply(fd, "OK isp.mirror=%d", v);
    } else if (!strcmp(param, "audio.codec")) {
        audio_codec_t c;
        if (audio_parse_codec(value, &c) != 0) { reply(fd, "ERR audio.codec want pcmu|pcma|l16|off"); return; }
        audio_set_codec(c);
        reply(fd, "OK audio.codec=%s", audio_codec_name(c));
    } else if (!strcmp(param, "audio.gain")) {
        int db = atoi(value);
        if (db < -20 || db > 20) { reply(fd, "ERR audio.gain range [-20,20]"); return; }
        audio_set_gain_db(db);
        reply(fd, "OK audio.gain=%d", audio_get_gain_db());
    } else if (!strcmp(param, "audio.mute")) {
        audio_set_mute(atoi(value) ? 1 : 0);
        reply(fd, "OK audio.mute=%d", audio_get_mute());
    } else if (!strcmp(param, "audio.voice_filter")) {
        if (strcmp(value, "0") && strcmp(value, "1")) {
            reply(fd, "ERR audio.voice_filter want 0|1");
            return;
        }
        audio_set_voice_filter(value[0] == '1');
        reply(fd, "OK audio.voice_filter=%d", audio_get_voice_filter());
    } else if (!strcmp(param, "audio.notch")) {
        if (strcmp(value, "0") && strcmp(value, "1")) {
            reply(fd, "ERR audio.notch want 0|1");
            return;
        }
        audio_set_notch(value[0] == '1');
        reply(fd, "OK audio.notch=%d", audio_get_notch());
    } else if (!strcmp(param, "audio.gate_level")) {
        char *end;
        long n = strtol(value, &end, 10);
        if (end == value || *end || n < 0 || n > AUDIO_GATE_MAX) {
            reply(fd, "ERR audio.gate_level range [0,%d]", AUDIO_GATE_MAX);
            return;
        }
        audio_set_gate_level((int)n);
        reply(fd, "OK audio.gate_level=%d", audio_get_gate_level());
    } else if (!strcmp(param, "audio.mic_gain")) {
        /* Applied by the capture thread before its next read (<= 32 ms);
         * GET audio.mic_gain then returns the driver's own readback. */
        char *end;
        long n = strtol(value, &end, 10);
        if (end == value || *end || audio_set_mic_gain((int)n) != 0) {
            reply(fd, "ERR audio.mic_gain range [0,7]");
            return;
        }
        reply(fd, "OK audio.mic_gain=%ld", n);
    } else if (nv_set(fd, param, value)) {
        /* handled by nv_set (it replies OK/ERR itself) */
    } else {
        reply(fd, "ERR unknown param %s", param);
    }
}

static void do_snap(int fd, const char *opt_path)
{
    const char *path = (opt_path && *opt_path) ? opt_path : "/tmp/snap.jpg";
    if (path[0] != '/' || strstr(path, "..") != NULL) {
        reply(fd, "ERR invalid snap path");
        return;
    }
    size_t nbytes = 0;
    /* Audit B F6: greyscale only when the night state *and* the tuning say so.
     * night.color_to_gray=0 keeps a colour stream at night, and the still has
     * to match the stream it is taken from. */
    night_tuning_t t;
    night_get_tuning(&t);
    int gray = (night_is_night() != 0 && t.color_to_gray != 0) ? 1 : 0;
    if (vi_capture_sub_jpeg(path, 78, gray, &nbytes) != 0) {
        reply(fd, "ERR snapshot capture failed");
        return;
    }
    reply(fd, "OK snap=%s bytes=%zu", path, nbytes);
}

static int read_line(int fd, char *buf, size_t cap)
{
    size_t i = 0;
    for (;;) {
        char c;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n <= 0) return -1;
        if (c == '\r') continue;
        if (c == '\n') { buf[i] = '\0'; return (int)i; }
        if (i < cap - 1) buf[i++] = c;
    }
}

static void handle_control_client(int fd)
{
    char line[256];
    for (;;) {
        int n = read_line(fd, line, sizeof(line));
        if (n < 0) return;
        if (n == 0) continue;

        char *save = NULL;
        char *cmd = strtok_r(line, " ", &save);
        if (!cmd) continue;

        if (!strcasecmp(cmd, "LIST")) {
            do_list(fd);
        } else if (!strcasecmp(cmd, "LIST_JSON")) {
            do_list_json(fd);
        } else if (!strcasecmp(cmd, "GET")) {
            char *param = strtok_r(NULL, " ", &save);
            if (!param) { reply(fd, "ERR GET requires a param name"); out_flush(fd); continue; }
            do_get(fd, param);
        } else if (!strcasecmp(cmd, "SET")) {
            char *param = strtok_r(NULL, " ", &save);
            char *value = strtok_r(NULL, " ", &save);
            if (!param || !value) { reply(fd, "ERR SET requires param and value"); out_flush(fd); continue; }
            do_set(fd, param, value);
        } else if (!strcasecmp(cmd, "SNAP")) {
            char *path = strtok_r(NULL, " ", &save);
            do_snap(fd, path);
        } else if (!strcasecmp(cmd, "METRICS")) {
            do_metrics(fd);
        } else if (!strcasecmp(cmd, "NIGHT")) {
            char *sub = strtok_r(NULL, " ", &save);
            do_night_cmd(fd, sub);
        } else {
            reply(fd, "ERR unknown command %s", cmd);
        }
        /* One write() per command, whatever it replied (Audit B F3/F4). */
        out_flush(fd);
    }
}

static void *control_accept_loop(void *arg)
{
    (void)arg;
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) { perror("[control] socket"); return NULL; }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  /* localhost only: no SET from the LAN */
    addr.sin_port        = htons(CONTROL_PORT);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(server_fd, 2) < 0) {
        perror("[control] bind/listen");
        close(server_fd);
        return NULL;
    }

    g_server_fd = server_fd;
    printf("[control] tuning server listening on 127.0.0.1:%d\n", CONTROL_PORT);

    /* poll, not a blocking accept: control_stop() sets g_control_running and
     * closes the fd, but a startup failure can reach stop before g_server_fd
     * is published. A 200 ms wake means the join always returns. */
    while (g_control_running) {
        struct pollfd pfd = { .fd = server_fd, .events = POLLIN };
        int p = poll(&pfd, 1, 200);
        if (!g_control_running) break;
        if (p < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (p == 0) continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;

        struct sockaddr_in client_addr;
        socklen_t alen = sizeof(client_addr);
        int fd = accept(server_fd, (struct sockaddr *)&client_addr, &alen);
        if (fd < 0) {
            if (errno == EINTR) continue;
            break;
        }

        /* Audit B F4: an idle local client used to block read_line() forever
         * on the accept thread, wedging every WebUI/ONVIF control command
         * until ak_rtsp restarted.  A 2 s read/send timeout turns that into a
         * closed connection, and TCP_NODELAY keeps the one-shot reply prompt. */
        struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        pthread_mutex_lock(&g_client_lock);
        if (g_client_fd >= 0) close(g_client_fd);
        g_client_fd = fd;
        pthread_mutex_unlock(&g_client_lock);

        handle_control_client(fd);

        pthread_mutex_lock(&g_client_lock);
        if (g_client_fd == fd) { close(fd); g_client_fd = -1; }
        pthread_mutex_unlock(&g_client_lock);
    }

    return NULL;
}

int control_start(void)
{
    /* Report the readout order the active sensor row asks for. main() applies
     * it to the ISP when non-zero; this keeps GET/LIST truthful even then. */
    g_isp_flip   = g_sensor_profile->default_flip;
    g_isp_mirror = g_sensor_profile->default_mirror;

    g_orig_stdout = dup(STDOUT_FILENO);
    int pipefd[2];
    if (pipe(pipefd) != 0) { perror("[control] pipe"); return -1; }
    if (dup2(pipefd[1], STDOUT_FILENO) < 0) { perror("[control] dup2"); return -1; }
    close(pipefd[1]);
    g_log_pipe_r = pipefd[0];
    setvbuf(stdout, NULL, _IOLBF, 0);

    if (pthread_create(&g_log_tid, NULL, log_pump, NULL) != 0) return -1;
    g_control_running = 1;
    if (pthread_create(&g_control_tid, NULL, control_accept_loop, NULL) != 0) {
        g_control_running = 0;
        return -1;
    }
    g_control_started = 1;
    return 0;
}

void control_stop(void)
{
    g_control_running = 0;
    if (g_server_fd >= 0) {
        shutdown(g_server_fd, SHUT_RDWR);
        close(g_server_fd);
        g_server_fd = -1;
    }
    pthread_mutex_lock(&g_client_lock);
    if (g_client_fd >= 0) {
        shutdown(g_client_fd, SHUT_RDWR);
        close(g_client_fd);
        g_client_fd = -1;
    }
    pthread_mutex_unlock(&g_client_lock);
    if (!g_control_started) return;
    pthread_join(g_control_tid, NULL);
    g_control_started = 0;
}

/* night.c reloads the day/night ISP calibration on every mode change; the AWB
 * gains in the reloaded calibration are the auto ones, so wb.mode (and any
 * manual override the client believes is still active) must go back to auto.
 * g_wb_manual is volatile: the night thread writes it while the control thread
 * reads it for LIST/GET and SET wb.*. */
void control_reset_wb_auto(void)
{
    g_wb_manual = 0;
}

/* night.c owns saturation while it applies night.color_to_gray.  Two values:
 * the user's (kept forever) and the temporary grayscale override.  This
 * replaces the old control_note_saturation(), which stored the override in
 * the same slot as the user's value - so leaving night mode wrote 0 over a
 * slider the user had moved. */
void control_apply_gray(int gray)
{
    int want;
    if (gray) {
        /* Entering/ staying gray: -50 is our "fully desaturated" delta. */
        want = -50;
    } else {
        /* Leaving gray: the ISP still holds -50, so rewrite the user's value
         * even when it is 0 (i.e. the profile default). */
        want = g_user_saturation;
    }
    if (gray || g_user_saturation != 0 || g_gray_active)
        isp_set_saturation(want);
    g_gray_active     = gray ? 1 : 0;
    g_isp_saturation  = want;
}

int control_get_user_saturation(void)
{
    return g_user_saturation;
}

/* Audit B F2: a day/night calibration reload restores the profile's own
 * picture controls, while GET/LIST keep reporting the user's values.  Re-send
 * anything the user actually asked for (0 = "profile default", nothing to do)
 * right after isp_reset_picture_baselines().  Saturation is skipped while the
 * grayscale override owns the ISP: apply_gray() writes it a moment later. */
void control_reapply_picture(void)
{
    if (!g_gray_active && g_user_saturation != 0) isp_set_saturation(g_user_saturation);
    if (g_isp_contrast   != 0) isp_set_contrast(g_isp_contrast);
    if (g_isp_brightness != 0) isp_set_brightness(g_isp_brightness);
    if (g_isp_sharpness  != 0) isp_set_sharpness(g_isp_sharpness);
    if (g_isp_saturation || g_isp_contrast || g_isp_brightness || g_isp_sharpness) {
        printf("[control] picture re-applied after day/night reload: saturation=%d "
               "(user=%d gray=%d) contrast=%d brightness=%d sharpness=%d\n",
               g_isp_saturation, g_user_saturation, g_gray_active,
               g_isp_contrast, g_isp_brightness, g_isp_sharpness);
        fflush(stdout);
    }
}
