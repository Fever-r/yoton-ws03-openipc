/* SPDX-License-Identifier: MIT
 * ws03_motor.c - Clean-room PTZ stepper daemon & CLI for Yoton WS03 (Anyka AK3918AV130).
 *
 * Confirmed hardware mapping (assembled units, live video, 2026-12-05):
 *   Pan  (Horizontal, H): GPIOs {50, 24, 25, 27}, hw_dir=+1 is Right, max 4039 half-steps (355 deg)
 *   Tilt (Vertical,   V): GPIOs {65, 66, 26, 58}, hw_dir=+1 is Up,    max  967 half-steps ( 85 deg)
 *   The earlier bare-board guess (AUX_RE_NOTES.md) had pan and tilt swapped: with
 *   pan={65,66,26,58} a Right command moved the head Up, and Up moved it Left.
 *   8-step half-stepping table:    {0x01, 0x03, 0x02, 0x06, 0x04, 0x0c, 0x08, 0x09}
 *   Coils are ALWAYS driven 0,0,0,0 immediately when idle or stopped.
 */
#include "ws03_common.h"
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/un.h>

#define DEFAULT_SOCK "/var/run/ws03-motor.sock"
#define DEFAULT_PRESETS "/etc/ws03_presets.conf"
#define FALLBACK_PRESETS "/tmp/ws03_presets.conf"
#define MAX_PRESETS 8

static const uint8_t HALF_STEP[8] = { 0x01, 0x03, 0x02, 0x06, 0x04, 0x0c, 0x08, 0x09 };
static int g_pan_pins[4]  = { 50, 24, 25, 27 };
static int g_tilt_pins[4] = { 65, 66, 26, 58 };
static int g_pan_fds[4]   = { -1, -1, -1, -1 };
static int g_tilt_fds[4]  = { -1, -1, -1, -1 };

struct preset_t {
    int used;
    int pan;
    int tilt;
    char name[32];
};

static pthread_mutex_t g_lk = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t g_quit = 0;

static int g_pan = 2020, g_tilt = 512;
static int g_target_pan = 2020, g_target_tilt = 512;
static int g_max_pan = 4039, g_max_tilt = 967;
static int g_flip_pan = 0, g_flip_tilt = 0;
static int g_speed_hz = 400;
static int g_phase_pan = 0, g_phase_tilt = 0;
static int g_cont_vx = 0, g_cont_vy = 0;
static long long g_cont_expire_ms = 0;
static int g_homing = 0;
static int g_homed = 0;
static int g_moving = 0;
static struct preset_t g_presets[MAX_PRESETS];

static const char *sock_path(void) {
    const char *e = getenv("WS03_MOTOR_SOCK");
    return (e && *e) ? e : DEFAULT_SOCK;
}

static const char *preset_path(void) {
    const char *e = getenv("WS03_PRESET_FILE");
    if (e && *e) return e;
    if (access("/etc", W_OK) == 0) return DEFAULT_PRESETS;
    return FALLBACK_PRESETS;
}

static void coils_off_axis(int fds[4], const int pins[4]) {
    for (int i = 0; i < 4; i++) {
        if (fds[i] >= 0) ws03_gpio_fd_write(fds[i], 0);
        else ws03_gpio_write(pins[i], 0);
    }
}

static void coils_off_all(void) {
    coils_off_axis(g_pan_fds, g_pan_pins);
    coils_off_axis(g_tilt_fds, g_tilt_pins);
}

static void apply_phase(int fds[4], int phase) {
    uint8_t mask = HALF_STEP[phase & 7];
    for (int i = 0; i < 4; i++) {
        if (fds[i] >= 0)
            ws03_gpio_fd_write(fds[i], (mask >> i) & 1);
    }
}

static void on_sig(int sig) {
    (void)sig;
    g_quit = 1;
    coils_off_all();
}

static void presets_load(void) {
    memset(g_presets, 0, sizeof(g_presets));
    FILE *f = fopen(preset_path(), "r");
    if (!f && strcmp(preset_path(), DEFAULT_PRESETS) != 0)
        f = fopen(DEFAULT_PRESETS, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        int id, px, py;
        char nm[32] = {0};
        if (sscanf(line, "%d %d %d %31s", &id, &px, &py, nm) >= 3 && id >= 0 && id < MAX_PRESETS) {
            g_presets[id].used = 1;
            g_presets[id].pan  = px;
            g_presets[id].tilt = py;
            if (!nm[0]) snprintf(nm, sizeof(nm), "Preset%d", id);
            snprintf(g_presets[id].name, sizeof(g_presets[id].name), "%s", nm);
        }
    }
    fclose(f);
}

static void presets_save(void) {
    char buf[1024];
    size_t off = 0;
    for (int i = 0; i < MAX_PRESETS; i++) {
        if (!g_presets[i].used) continue;
        off += (size_t)snprintf(buf + off, sizeof(buf) - off, "%d %d %d %s\n",
                                i, g_presets[i].pan, g_presets[i].tilt,
                                g_presets[i].name[0] ? g_presets[i].name : "Preset");
        if (off >= sizeof(buf) - 64) break;
    }
    buf[off] = '\0';
    if (ws03_write_atomic(preset_path(), buf) < 0)
        ws03_write_atomic(FALLBACK_PRESETS, buf);
}

static int init_motor_gpios(void) {
    int ok = 0;
    for (int i = 0; i < 4; i++) {
        if (ws03_gpio_ensure_out(g_pan_pins[i], 0) == 0)
            g_pan_fds[i] = ws03_gpio_open_value(g_pan_pins[i]);
        else ok = -1;
        if (ws03_gpio_ensure_out(g_tilt_pins[i], 0) == 0)
            g_tilt_fds[i] = ws03_gpio_open_value(g_tilt_pins[i]);
        else ok = -1;
    }
    coils_off_all();
    return ok;
}

static void step_axis_once(int is_pan, int dir) {
    /* dir: +1 or -1 logical coordinate */
    int hw_dir = dir;
    if (is_pan && g_flip_pan) hw_dir = -hw_dir;
    if (!is_pan && g_flip_tilt) hw_dir = -hw_dir;
    if (is_pan) {
        g_phase_pan = (g_phase_pan + (hw_dir > 0 ? 1 : 7)) & 7;
        apply_phase(g_pan_fds, g_phase_pan);
    } else {
        g_phase_tilt = (g_phase_tilt + (hw_dir > 0 ? 1 : 7)) & 7;
        apply_phase(g_tilt_fds, g_phase_tilt);
    }
}

static void *stepper_thread(void *arg) {
    (void)arg;
    int was_active_pan = 0, was_active_tilt = 0;

    while (!g_quit) {
        int do_pan = 0, do_tilt = 0, hz = 400, homing_step = 0;

        pthread_mutex_lock(&g_lk);
        hz = g_speed_hz;
        if (hz < 50) hz = 50;
        if (hz > 1000) hz = 1000;

        long long now = ws03_mono_ms();
        if (g_cont_vx != 0 || g_cont_vy != 0) {
            if (now >= g_cont_expire_ms) {
                g_cont_vx = 0;
                g_cont_vy = 0;
                g_target_pan = g_pan;
                g_target_tilt = g_tilt;
            } else {
                if (g_cont_vx > 0 && g_pan < g_max_pan) g_target_pan = g_pan + 1;
                else if (g_cont_vx < 0 && g_pan > 0)    g_target_pan = g_pan - 1;
                if (g_cont_vy > 0 && g_tilt < g_max_tilt) g_target_tilt = g_tilt + 1;
                else if (g_cont_vy < 0 && g_tilt > 0)     g_target_tilt = g_tilt - 1;
            }
        }

        if (g_homing > 0) {
            homing_step = g_homing;
        } else {
            if (g_pan < g_target_pan) { do_pan = +1; g_pan++; }
            else if (g_pan > g_target_pan) { do_pan = -1; g_pan--; }

            if (g_tilt < g_target_tilt) { do_tilt = +1; g_tilt++; }
            else if (g_tilt > g_target_tilt) { do_tilt = -1; g_tilt--; }
        }
        g_moving = (do_pan != 0 || do_tilt != 0 || homing_step != 0) ? 1 : 0;
        pthread_mutex_unlock(&g_lk);

        if (homing_step > 0) {
            /* Stall-homing: sweep negative for max_steps + 64 margin, set 0, move to center */
            int sweep_p = g_max_pan + 64;
            int sweep_t = g_max_tilt + 32;
            int max_n = (sweep_p > sweep_t) ? sweep_p : sweep_t;
            for (int i = 0; i < max_n && !g_quit; i++) {
                pthread_mutex_lock(&g_lk);
                int abort_h = (g_homing == 0);
                pthread_mutex_unlock(&g_lk);
                if (abort_h) break;
                if (i < sweep_p) step_axis_once(1, -1);
                if (i < sweep_t) step_axis_once(0, -1);
                struct timespec ts = { 0, 2200000L }; /* ~450 Hz */
                clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
            }
            coils_off_all();
            pthread_mutex_lock(&g_lk);
            if (g_homing > 0) {
                g_pan = 0;
                g_tilt = 0;
                g_target_pan = g_max_pan / 2;
                g_target_tilt = 512 < g_max_tilt ? 512 : (g_max_tilt / 2);
                g_homing = 0;
                g_homed = 1;
            }
            pthread_mutex_unlock(&g_lk);
            continue;
        }

        if (do_pan != 0) {
            step_axis_once(1, do_pan);
            was_active_pan = 1;
        } else if (was_active_pan) {
            coils_off_axis(g_pan_fds, g_pan_pins);
            was_active_pan = 0;
        }

        if (do_tilt != 0) {
            step_axis_once(0, do_tilt);
            was_active_tilt = 1;
        } else if (was_active_tilt) {
            coils_off_axis(g_tilt_fds, g_tilt_pins);
            was_active_tilt = 0;
        }

        if (do_pan != 0 || do_tilt != 0) {
            long ns = 1000000000L / hz;
            struct timespec ts = { ns / 1000000000L, ns % 1000000000L };
            clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
        } else {
            ws03_sleep_ms(15);
        }
    }
    coils_off_all();
    return NULL;
}

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void handle_ipc_cmd(char *cmd, char *resp, size_t rcap) {
    char *save = NULL;
    char *op = strtok_r(cmd, " \t\r\n", &save);
    if (!op) { snprintf(resp, rcap, "{\"ok\":false,\"err\":\"empty\"}\n"); return; }

    pthread_mutex_lock(&g_lk);
    if (strcmp(op, "STATUS") == 0) {
        snprintf(resp, rcap,
                 "{\"pan\":%d,\"tilt\":%d,\"max_pan\":%d,\"max_tilt\":%d,\"speed\":%d,\"moving\":%d,\"homed\":%d}\n",
                 g_pan, g_tilt, g_max_pan, g_max_tilt, g_speed_hz, g_moving, g_homed);
    } else if (strcmp(op, "STOP") == 0) {
        g_homing = 0;
        g_cont_vx = g_cont_vy = 0;
        g_target_pan = g_pan;
        g_target_tilt = g_tilt;
        g_moving = 0;
        coils_off_all();
        snprintf(resp, rcap, "{\"ok\":true,\"pan\":%d,\"tilt\":%d}\n", g_pan, g_tilt);
    } else if (strcmp(op, "MOVE") == 0) {
        int dx = atoi(strtok_r(NULL, " \t\r\n", &save) ?: "0");
        int dy = atoi(strtok_r(NULL, " \t\r\n", &save) ?: "0");
        char *shz = strtok_r(NULL, " \t\r\n", &save);
        if (shz && atoi(shz) > 0) g_speed_hz = clamp_int(atoi(shz), 50, 1000);
        g_cont_vx = g_cont_vy = 0;
        g_homing = 0;
        g_target_pan  = clamp_int(g_pan + dx, 0, g_max_pan);
        g_target_tilt = clamp_int(g_tilt + dy, 0, g_max_tilt);
        snprintf(resp, rcap, "{\"ok\":true,\"target_pan\":%d,\"target_tilt\":%d}\n", g_target_pan, g_target_tilt);
    } else if (strcmp(op, "GOTO") == 0) {
        int ax = atoi(strtok_r(NULL, " \t\r\n", &save) ?: "0");
        int ay = atoi(strtok_r(NULL, " \t\r\n", &save) ?: "0");
        char *shz = strtok_r(NULL, " \t\r\n", &save);
        if (shz && atoi(shz) > 0) g_speed_hz = clamp_int(atoi(shz), 50, 1000);
        g_cont_vx = g_cont_vy = 0;
        g_homing = 0;
        g_target_pan  = clamp_int(ax, 0, g_max_pan);
        g_target_tilt = clamp_int(ay, 0, g_max_tilt);
        snprintf(resp, rcap, "{\"ok\":true,\"target_pan\":%d,\"target_tilt\":%d}\n", g_target_pan, g_target_tilt);
    } else if (strcmp(op, "CONT") == 0) {
        int vx = atoi(strtok_r(NULL, " \t\r\n", &save) ?: "0");
        int vy = atoi(strtok_r(NULL, " \t\r\n", &save) ?: "0");
        int tms = atoi(strtok_r(NULL, " \t\r\n", &save) ?: "1500");
        char *shz = strtok_r(NULL, " \t\r\n", &save);
        if (shz && atoi(shz) > 0) g_speed_hz = clamp_int(atoi(shz), 50, 1000);
        g_homing = 0;
        g_cont_vx = (vx > 0) ? 1 : (vx < 0 ? -1 : 0);
        g_cont_vy = (vy > 0) ? 1 : (vy < 0 ? -1 : 0);
        g_cont_expire_ms = ws03_mono_ms() + clamp_int(tms, 50, 60000);
        if (g_cont_vx == 0 && g_cont_vy == 0) {
            g_target_pan = g_pan;
            g_target_tilt = g_tilt;
        }
        snprintf(resp, rcap, "{\"ok\":true,\"vx\":%d,\"vy\":%d,\"timeout_ms\":%d}\n", g_cont_vx, g_cont_vy, tms);
    } else if (strcmp(op, "HOME") == 0) {
        char *mode = strtok_r(NULL, " \t\r\n", &save);
        g_cont_vx = g_cont_vy = 0;
        if (mode && strcmp(mode, "quick") == 0) {
            g_pan = g_target_pan = g_max_pan / 2;
            g_tilt = g_target_tilt = 512 < g_max_tilt ? 512 : (g_max_tilt / 2);
            g_homed = 1;
            snprintf(resp, rcap, "{\"ok\":true,\"quick_homed\":1}\n");
        } else {
            g_homing = 1;
            snprintf(resp, rcap, "{\"ok\":true,\"homing\":1}\n");
        }
    } else if (strcmp(op, "PRESET_LIST") == 0) {
        size_t off = (size_t)snprintf(resp, rcap, "{\"presets\":[");
        int first = 1;
        for (int i = 0; i < MAX_PRESETS; i++) {
            if (!g_presets[i].used) continue;
            off += (size_t)snprintf(resp + off, rcap - off, "%s{\"id\":%d,\"pan\":%d,\"tilt\":%d,\"name\":\"%s\"}",
                                    first ? "" : ",", i, g_presets[i].pan, g_presets[i].tilt, g_presets[i].name);
            first = 0;
        }
        snprintf(resp + off, rcap - off, "]}\n");
    } else if (strcmp(op, "PRESET_SAVE") == 0) {
        int id = atoi(strtok_r(NULL, " \t\r\n", &save) ?: "-1");
        char *nm = strtok_r(NULL, " \t\r\n", &save);
        if (id < 0 || id >= MAX_PRESETS) {
            snprintf(resp, rcap, "{\"ok\":false,\"err\":\"bad preset id\"}\n");
        } else {
            g_presets[id].used = 1;
            g_presets[id].pan  = g_pan;
            g_presets[id].tilt = g_tilt;
            snprintf(g_presets[id].name, sizeof(g_presets[id].name), "%s", (nm && *nm) ? nm : "Preset");
            presets_save();
            snprintf(resp, rcap, "{\"ok\":true,\"saved\":%d,\"pan\":%d,\"tilt\":%d}\n", id, g_pan, g_tilt);
        }
    } else if (strcmp(op, "PRESET_GOTO") == 0) {
        int id = atoi(strtok_r(NULL, " \t\r\n", &save) ?: "-1");
        if (id < 0 || id >= MAX_PRESETS || !g_presets[id].used) {
            snprintf(resp, rcap, "{\"ok\":false,\"err\":\"preset empty\"}\n");
        } else {
            g_cont_vx = g_cont_vy = 0;
            g_homing = 0;
            g_target_pan  = clamp_int(g_presets[id].pan, 0, g_max_pan);
            g_target_tilt = clamp_int(g_presets[id].tilt, 0, g_max_tilt);
            snprintf(resp, rcap, "{\"ok\":true,\"goto\":%d,\"target_pan\":%d,\"target_tilt\":%d}\n",
                     id, g_target_pan, g_target_tilt);
        }
    } else if (strcmp(op, "PRESET_DEL") == 0) {
        int id = atoi(strtok_r(NULL, " \t\r\n", &save) ?: "-1");
        if (id >= 0 && id < MAX_PRESETS) {
            g_presets[id].used = 0;
            presets_save();
            snprintf(resp, rcap, "{\"ok\":true,\"deleted\":%d}\n", id);
        } else {
            snprintf(resp, rcap, "{\"ok\":false,\"err\":\"bad preset id\"}\n");
        }
    } else {
        snprintf(resp, rcap, "{\"ok\":false,\"err\":\"unknown cmd\"}\n");
    }
    pthread_mutex_unlock(&g_lk);
}

static int run_daemon(const char *conf_path) {
    ws03_gpio_init_root();
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    if (conf_path) {
        g_flip_pan  = (int)ws03_conf_long(conf_path, "ptz.flip_pan", g_flip_pan, 0, 1);
        g_flip_tilt = (int)ws03_conf_long(conf_path, "ptz.flip_tilt", g_flip_tilt, 0, 1);
        g_speed_hz  = (int)ws03_conf_long(conf_path, "ptz.speed", g_speed_hz, 50, 1000);
        if (ws03_conf_long(conf_path, "ptz.swap_hv", 0, 0, 1) == 1) {
            for (int i = 0; i < 4; i++) {
                int t = g_pan_pins[i];
                g_pan_pins[i] = g_tilt_pins[i];
                g_tilt_pins[i] = t;
            }
        }
    }

    presets_load();
    init_motor_gpios();

    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sfd < 0) { perror("socket"); return 1; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path());
    unlink(addr.sun_path);
    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(sfd, 8) < 0) {
        perror("bind/listen");
        close(sfd);
        return 1;
    }

    pthread_t tid;
    if (pthread_create(&tid, NULL, stepper_thread, NULL) != 0) {
        perror("pthread_create");
        close(sfd);
        return 1;
    }

    while (!g_quit) {
        struct pollfd pfd = { .fd = sfd, .events = POLLIN };
        int r = poll(&pfd, 1, 250);
        if (r <= 0) continue;
        int cfd = accept(sfd, NULL, NULL);
        if (cfd < 0) continue;
        char req[256] = {0}, resp[1024] = {0};
        ssize_t n = read(cfd, req, sizeof(req) - 1);
        if (n > 0) {
            req[n] = '\0';
            handle_ipc_cmd(req, resp, sizeof(resp));
            (void)write(cfd, resp, strlen(resp));
        }
        close(cfd);
    }

    pthread_join(tid, NULL);
    close(sfd);
    unlink(addr.sun_path);
    coils_off_all();
    return 0;
}

static int send_ipc(const char *line) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { perror("socket"); return 1; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path());
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "{\"ok\":false,\"err\":\"ws03-motor daemon not running (%s)\"}\n", strerror(errno));
        close(fd);
        return 1;
    }
    (void)write(fd, line, strlen(line));
    char resp[1024];
    ssize_t n = read(fd, resp, sizeof(resp) - 1);
    close(fd);
    if (n <= 0) return 1;
    resp[n] = '\0';
    fputs(resp, stdout);
    return (strstr(resp, "\"ok\":false") != NULL) ? 1 : 0;
}

/* Electrical pin-walk diagnostic: proves all 8 GPIOs toggle high & low cleanly
 * and read back accurately in sysfs even when physical motors are disconnected. */
static int run_diag(void) {
    ws03_gpio_init_root();
    int all_pins[8] = { 50, 24, 25, 27, 65, 66, 26, 58 };
    int pass = 0;
    printf("{\"pins\":[");
    for (int i = 0; i < 8; i++) {
        int p = all_pins[i];
        int r0 = ws03_gpio_ensure_out(p, 0);
        ws03_gpio_write(p, 1);
        ws03_sleep_ms(20);
        int hi = ws03_gpio_read(p);
        ws03_gpio_write(p, 0);
        ws03_sleep_ms(10);
        int lo = ws03_gpio_read(p);
        int ok = (r0 == 0 && hi == 1 && lo == 0) ? 1 : 0;
        if (ok) pass++;
        printf("%s{\"gpio\":%d,\"hi\":%d,\"lo\":%d,\"ok\":%d}", i ? "," : "", p, hi, lo, ok);
    }
    printf("],\"passed\":%d,\"total\":8,\"ok\":%s}\n", pass, pass == 8 ? "true" : "false");
    return (pass == 8) ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: ws03-motor {daemon|status|move|goto|cont|stop|home|preset|diag}\n");
        return 64;
    }
    const char *sub = argv[1];
    if (strcmp(sub, "daemon") == 0) {
        const char *conf = "/etc/ws03.conf";
        for (int i = 2; i < argc - 1; i++)
            if (strcmp(argv[i], "--conf") == 0) conf = argv[++i];
        return run_daemon(conf);
    }
    if (strcmp(sub, "diag") == 0)
        return run_diag();
    if (strcmp(sub, "status") == 0)
        return send_ipc("STATUS\n");
    if (strcmp(sub, "stop") == 0)
        return send_ipc("STOP\n");
    if (strcmp(sub, "home") == 0) {
        if (argc >= 3 && strcmp(argv[2], "--quick") == 0)
            return send_ipc("HOME quick\n");
        return send_ipc("HOME full\n");
    }
    if (strcmp(sub, "move") == 0 || strcmp(sub, "goto") == 0 || strcmp(sub, "cont") == 0) {
        int x = 0, y = 0, s = 0, t = 1500;
        for (int i = 2; i < argc - 1; i++) {
            if (strcmp(argv[i], "-x") == 0) x = atoi(argv[++i]);
            else if (strcmp(argv[i], "-y") == 0) y = atoi(argv[++i]);
            else if (strcmp(argv[i], "-s") == 0) s = atoi(argv[++i]);
            else if (strcmp(argv[i], "-t") == 0) t = atoi(argv[++i]);
        }
        char cmd[128];
        if (strcmp(sub, "move") == 0)
            snprintf(cmd, sizeof(cmd), "MOVE %d %d %d\n", x, y, s);
        else if (strcmp(sub, "goto") == 0)
            snprintf(cmd, sizeof(cmd), "GOTO %d %d %d\n", x, y, s);
        else
            snprintf(cmd, sizeof(cmd), "CONT %d %d %d %d\n", x, y, t, s);
        return send_ipc(cmd);
    }
    if (strcmp(sub, "preset") == 0 && argc >= 3) {
        const char *act = argv[2];
        char cmd[128];
        if (strcmp(act, "list") == 0)
            snprintf(cmd, sizeof(cmd), "PRESET_LIST\n");
        else if (strcmp(act, "save") == 0 && argc >= 4)
            snprintf(cmd, sizeof(cmd), "PRESET_SAVE %d %s\n", atoi(argv[3]), argc >= 5 ? argv[4] : "Preset");
        else if (strcmp(act, "goto") == 0 && argc >= 4)
            snprintf(cmd, sizeof(cmd), "PRESET_GOTO %d\n", atoi(argv[3]));
        else if (strcmp(act, "del") == 0 && argc >= 4)
            snprintf(cmd, sizeof(cmd), "PRESET_DEL %d\n", atoi(argv[3]));
        else return 64;
        return send_ipc(cmd);
    }
    return 64;
}
