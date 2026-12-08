/* SPDX-License-Identifier: MIT
 * ws03_io.c - Multi-call auxiliary I/O binary for Yoton WS03 (Anyka AK3918AV130):
 *   - ws03-led:     Status Indicator A (GPIO 68, active-low per factory.json) &
 *                   Status Indicator B (GPIO 69, active-high) + Stealth Mode
 *   - ws03-buttond: Reset button daemon on GPIO 70 (active-low).
 *     Hold 3-5 s: beep + LED flash, release = camera reset (reboot, config kept).
 *     Hold 5-7 s: rising chime + 2 flashes, release = factory + network reset.
 *     Hold >= 7 s: falling chime + 2 flashes = cancel (until released).
 *     Short press (< 3 s) while a setup-page claim is waiting for the owner:
 *     confirms it (runs /usr/lib/ws03/claim-commit). Proof of holding the camera.
 *   - ws03-pwm:     PWM3 (GPIO 55, /pwm3@08000370) via /sys/class/pwm/pwmchip*
 *   - ws03-dnsd:    setup-AP captive DNS: answers every A query with one address,
 *     so a phone's connectivity check lands on the setup page and opens it.
 */
#include "ws03_common.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <syslog.h>

#define GPIO_LED_A   68 /* Blue LED on IR ring STA wire: active-low (0=ON, 1=OFF) */
#define GPIO_LED_B   69 /* Secondary status LED: active-high (1=ON, 0=OFF) */
#define GPIO_RESET   70 /* Reset button input: active-low (1=idle, 0=pressed) */
#define STEALTH_FILE "/tmp/ws03_led_stealth"

static volatile sig_atomic_t g_quit = 0;
static void on_sig(int sig) { (void)sig; g_quit = 1; }

/* ---- ws03-led ---------------------------------------------------------- */

static int led_get_logical(int gpio, int active_low) {
    int raw = ws03_gpio_read(gpio);
    if (raw < 0) return 0;
    return active_low ? (raw == 0 ? 1 : 0) : (raw == 1 ? 1 : 0);
}

static int led_set_logical(int gpio, int active_low, int on) {
    int raw = active_low ? (on ? 0 : 1) : (on ? 1 : 0);
    int r = ws03_gpio_ensure_out(gpio, raw);
    if (r < 0) return r;
    return ws03_gpio_write(gpio, raw);
}

static int is_stealth(void) {
    if (ws03_read_ll(STEALTH_FILE, -1) == 1) return 1;
    if (ws03_conf_long("/etc/ws03.conf", "led.stealth", 0, 0, 1) == 1) return 1;
    return 0;
}

static int main_led(int argc, char **argv) {
    ws03_gpio_init_root();
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        printf("{\"led_a\":%d,\"led_b\":%d,\"stealth\":%d}\n",
               led_get_logical(GPIO_LED_A, 1),
               led_get_logical(GPIO_LED_B, 0),
               is_stealth());
        return 0;
    }
    if (strcmp(argv[1], "stealth") == 0 && argc >= 3) {
        int st = atoi(argv[2]) ? 1 : 0;
        ws03_write_atomic(STEALTH_FILE, st ? "1\n" : "0\n");
        if (st) {
            led_set_logical(GPIO_LED_A, 1, 0);
            led_set_logical(GPIO_LED_B, 0, 0);
        }
        printf("{\"led_a\":%d,\"led_b\":%d,\"stealth\":%d}\n",
               led_get_logical(GPIO_LED_A, 1), led_get_logical(GPIO_LED_B, 0), st);
        return 0;
    }
    if (argc >= 3) {
        const char *which = argv[1];
        const char *state = argv[2];
        int stealth = is_stealth();
        int do_a = (strcmp(which, "a") == 0 || strcmp(which, "both") == 0);
        int do_b = (strcmp(which, "b") == 0 || strcmp(which, "both") == 0);
        if (!do_a && !do_b) return 64;

        if (do_a) {
            int cur = led_get_logical(GPIO_LED_A, 1);
            int target = (strcmp(state, "on") == 0) ? 1 : (strcmp(state, "off") == 0 ? 0 : !cur);
            if (stealth && target) target = 0;
            led_set_logical(GPIO_LED_A, 1, target);
        }
        if (do_b) {
            int cur = led_get_logical(GPIO_LED_B, 0);
            int target = (strcmp(state, "on") == 0) ? 1 : (strcmp(state, "off") == 0 ? 0 : !cur);
            if (stealth && target) target = 0;
            led_set_logical(GPIO_LED_B, 0, target);
        }
        printf("{\"led_a\":%d,\"led_b\":%d,\"stealth\":%d}\n",
               led_get_logical(GPIO_LED_A, 1), led_get_logical(GPIO_LED_B, 0), stealth);
        return 0;
    }
    fprintf(stderr, "Usage: ws03-led {status | stealth <0|1> | <a|b|both> <on|off|toggle>}\n");
    return 64;
}

/* ---- ws03-buttond ------------------------------------------------------ */

/* Reset button (GPIO 70, active-low), measured from press to release:
 *   < 150 ms      bounce, ignored
 *   150 ms..3 s   short press: run /etc/ws03_button_short.sh if present
 *   3 s..5 s      armed (1 beep, 1 LED flash-off): release = camera reset
 *                 (plain reboot; Wi-Fi, password and config are kept)
 *   5 s..7 s      armed (rising 2-tone chime, 2 LED flash-offs): release =
 *                 full factory + network reset, then reboot
 *   >= 7 s        cancel (falling 2-tone chime, 2 LED flash-offs): latched
 *                 dead until the button is released and pressed again
 * LED A is forced ON from the press (even in stealth mode) so the user always
 * sees feedback; the pre-press state is restored on a short press or a cancel.
 * Everything runs from one 25 ms poll loop: the LED cues are timestamped steps
 * (no sleeping), so a release is never missed, and the beeps are fork()+execv()
 * children that are reaped with waitpid(WNOHANG). */

#define BTN_POLL_MS      25
#define BTN_BOUNCE_MS    150
#define BTN_CAM_MS       3000
#define BTN_NET_MS       5000
#define BTN_CANCEL_MS    7000
#define BTN_AUDIO_WAIT_MS 1500 /* max wait for a beep to finish before rebooting */

#define LEDV_OFF   0
#define LEDV_ON    1
#define LEDV_SAVED 2 /* the LED A state saved at the press */

struct led_step { int at_ms; int val; };
static const struct led_step PAT_ONE[]    = { {0, LEDV_OFF}, {120, LEDV_ON} };
static const struct led_step PAT_TWO[]    = { {0, LEDV_OFF}, {120, LEDV_ON}, {180, LEDV_OFF}, {320, LEDV_ON} };
static const struct led_step PAT_CANCEL[] = { {0, LEDV_OFF}, {120, LEDV_ON}, {180, LEDV_OFF}, {320, LEDV_SAVED} };

/* Start `argv` (argv[0] = path) detached: no shell, stdio on /dev/null, never waited for here. */
static void spawn_detached(char *const argv[]) {
    pid_t pid = fork();
    if (pid != 0) {
        if (pid < 0) syslog(LOG_WARNING, "fork failed for %s: %s", argv[0], strerror(errno));
        return;
    }
    int dn = open("/dev/null", O_RDWR);
    if (dn >= 0) {
        dup2(dn, 0); dup2(dn, 1); dup2(dn, 2);
        if (dn > 2) close(dn);
    }
    execv(argv[0], argv);
    _exit(127);
}

/* Same, but wait for the child (used for fw_setenv in the factory reset). */
static int run_wait(char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, 0); dup2(dn, 1); dup2(dn, 2);
            if (dn > 2) close(dn);
        }
        execv(argv[0], argv);
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void reap_children(void) {
    while (waitpid(-1, NULL, WNOHANG) > 0)
        ;
}

/* Let a beep that is still playing finish (bounded) before the reboot cuts it off. */
static void wait_audio_done(void) {
    for (int waited = 0; waited < BTN_AUDIO_WAIT_MS; waited += BTN_POLL_MS) {
        pid_t r = waitpid(-1, NULL, WNOHANG);
        if (r < 0) return; /* no children left */
        if (r == 0) ws03_sleep_ms(BTN_POLL_MS);
    }
}

static void play_chime(const char *audio_bin, int which) {
    char *a_cam[]    = { (char *)audio_bin, "chime", "880:120", NULL };
    char *a_net[]    = { (char *)audio_bin, "chime", "700:120", "1100:140", "--gap", "60", NULL };
    char *a_cancel[] = { (char *)audio_bin, "chime", "1100:120", "700:140", "--gap", "60", NULL };
    spawn_detached(which == 1 ? a_cam : (which == 2 ? a_net : a_cancel));
}

/* Expire plaintext-in-hex even if the browser closes without polling. */
static void expire_pending_claim(const char *path) {
    struct timespec now;
    if (access(path, F_OK) != 0 || clock_gettime(CLOCK_BOOTTIME, &now) != 0) return;
    const char *lock = getenv("WS03_CLAIM_LOCK");
    if (!lock || !*lock) lock = "/var/run/ws03-claim.lock";
    int fd = open(lock, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return;
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
        FILE *f = fopen(path, "re");
        if (f) {
            char line[128];
            long long t = -1;
            while (fgets(line, sizeof(line), f))
                if (sscanf(line, "t=%lld", &t) == 1) break;
            fclose(f);
            if (t < 0 || t > (long long)now.tv_sec || (long long)now.tv_sec - t >= 120)
                unlink(path);
        }
    }
    close(fd);
}

/* Default factory + network reset (WS03_RESET_CMD replaces all of this in host tests). */
static int factory_reset_default(const char *wpa_conf) {
    char *reset_claim[] = { "/usr/lib/ws03/reset-claim", NULL };
    if (run_wait(reset_claim) != 0) return -1;
    unlink(wpa_conf);

    const char *fw = getenv("WS03_FW_SETENV");
    static const char *const fw_paths[] = { "/usr/sbin/fw_setenv", "/sbin/fw_setenv", "/usr/bin/fw_setenv", NULL };
    if (!fw || !*fw) {
        for (int i = 0; fw_paths[i]; i++)
            if (access(fw_paths[i], X_OK) == 0) { fw = fw_paths[i]; break; }
    }
    if (fw && *fw && access(fw, X_OK) == 0) {
        /* fw_setenv with a name and no value deletes the variable */
        char *c1[] = { (char *)fw, "wlanssid", NULL };
        char *c2[] = { (char *)fw, "wlanpass", NULL };
        run_wait(c1);
        run_wait(c2);
    }

    /* OpenIPC's init mounts the jffs2 overlay with upperdir=/overlay/root
     * (seen on the flashed ov3: "overlay / overlay ...,upperdir=/overlay/root").
     * ov3 looked only at /overlay/upper, found nothing, and fell through to the
     * shadow-only branch, so ws03.conf and the hostname override survived a
     * 5-7 s reset. /overlay/upper is kept as a second guess for other layouts. */
    const char *upper = getenv("WS03_OVERLAY_UPPER");
    if (!upper || !*upper)
        upper = access("/overlay/root/etc", F_OK) == 0 ? "/overlay/root" : "/overlay/upper";
    if (access(upper, F_OK) == 0) {
        /* drop the changed copies: the read-only rootfs defaults show through again.
         * The fleet hostname override goes too, so the camera returns to the
         * stock ws03-<mac4> name and S95ws03 can rebuild it cleanly. */
        char p[300];
        snprintf(p, sizeof(p), "%s/etc/ws03.conf", upper);
        unlink(p);
        snprintf(p, sizeof(p), "%s/etc/hostname", upper);
        unlink(p);
        snprintf(p, sizeof(p), "%s/etc/hostname.auto", upper);
        unlink(p);
    }
    unlink("/etc/ws03_onvif_home");
    unlink("/etc/ws03_presets.conf");

    /* Pairing mode for the next boot: S95ws03 raises the setup AP even when an
     * SD card with an old ws03wifi.conf is still inserted. */
    const char *pairing = getenv("WS03_PAIRING_FILE");
    if (!pairing || !*pairing) pairing = "/etc/ws03_pairing";
    if (ws03_write_atomic(pairing, "1\n") != 0)
        syslog(LOG_WARNING, "could not create pairing marker %s", pairing);
    sync();
    return 0;
}

static int main_buttond(int argc, char **argv) {
    ws03_gpio_init_root();
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    int r = ws03_gpio_ensure_in(GPIO_RESET);
    if (r < 0) {
        fprintf(stderr, "ws03-buttond: failed to export GPIO %d (%d)\n", GPIO_RESET, r);
        return 1;
    }

    if (argc >= 2 && strcmp(argv[1], "--test-once") == 0) {
        int raw = ws03_gpio_read(GPIO_RESET);
        int pressed = (raw == 0) ? 1 : 0;
        printf("{\"gpio\":%d,\"pressed\":%d,\"raw\":%d}\n", GPIO_RESET, pressed, raw);
        return (raw < 0) ? 1 : 0;
    }

    int fd = ws03_gpio_open_value(GPIO_RESET);
    if (fd < 0) return 1;

    openlog("ws03-buttond", LOG_PID, LOG_DAEMON);
    syslog(LOG_INFO, "watching reset button on GPIO %d (active-low)", GPIO_RESET);

    /* Host tests redirect the destructive actions and the beeper (never set on the camera). */
    const char *reboot_cmd = getenv("WS03_REBOOT_CMD");
    if (!reboot_cmd || !*reboot_cmd) reboot_cmd = "/sbin/reboot";
    const char *reset_cmd = getenv("WS03_RESET_CMD");
    if (reset_cmd && !*reset_cmd) reset_cmd = NULL;
    const char *wpa_conf = getenv("WS03_WPA_CONF");
    if (!wpa_conf || !*wpa_conf) wpa_conf = "/etc/wpa_supplicant.conf";
    const char *audio_bin = getenv("WS03_AUDIO_BIN");
    if (!audio_bin || !*audio_bin) audio_bin = "/usr/bin/ws03-audio";
    const char *claim_pending = getenv("WS03_CLAIM_PENDING");
    if (!claim_pending || !*claim_pending) claim_pending = "/tmp/ws03_claim_pending";
    const char *claim_commit = getenv("WS03_CLAIM_COMMIT");
    if (!claim_commit || !*claim_commit) claim_commit = "/usr/lib/ws03/claim-commit";
    long long next_expiry_check = 0;

    int down = 0;              /* button currently held */
    long long press_start = 0;
    int led_saved = 0;         /* LED A state at press time */
    int stage = 0;             /* 0 none, 1 >=3 s, 2 >=5 s, 3 >=7 s (cancelled) */
    int canceled = 0;          /* latched until release */
    const struct led_step *pat = NULL; /* running LED cue, driven by timestamps */
    int pat_n = 0, pat_i = 0;
    long long pat_t0 = 0;

    while (!g_quit) {
        reap_children();
        int raw = ws03_gpio_fd_read(fd);
        long long now = ws03_mono_ms();
        if (now >= next_expiry_check) {
            expire_pending_claim(claim_pending);
            next_expiry_check = now + 1000;
        }

        if (raw >= 0) {
            int pressed = (raw == 0);
            if (pressed && !down) {
                down = 1;
                press_start = now;
                stage = 0;
                canceled = 0;
                pat = NULL;
                syslog(LOG_INFO, "reset button pressed");
                led_saved = led_get_logical(GPIO_LED_A, 1);
                led_set_logical(GPIO_LED_A, 1, 1); /* solid ON for the whole hold, even in stealth mode */
            } else if (pressed && down) {
                long long held = now - press_start;
                if (stage < 1 && held >= BTN_CAM_MS) {
                    stage = 1;
                    syslog(LOG_INFO, "reset button held 3 s: release = camera reset");
                    play_chime(audio_bin, 1);
                    pat = PAT_ONE; pat_n = 2; pat_i = 0; pat_t0 = now;
                }
                if (stage < 2 && held >= BTN_NET_MS) {
                    stage = 2;
                    syslog(LOG_INFO, "reset button held 5 s: release = factory + network reset");
                    play_chime(audio_bin, 2);
                    pat = PAT_TWO; pat_n = 4; pat_i = 0; pat_t0 = now;
                }
                if (stage < 3 && held >= BTN_CANCEL_MS) {
                    stage = 3;
                    canceled = 1;
                    syslog(LOG_INFO, "reset button held 7 s: cancelled until released");
                    play_chime(audio_bin, 3);
                    pat = PAT_CANCEL; pat_n = 4; pat_i = 0; pat_t0 = now;
                }
            } else if (!pressed && down) {
                long long held = now - press_start;
                down = 0;
                press_start = 0;
                pat = NULL; /* abandon any LED cue still running */
                syslog(LOG_INFO, "reset button released after %lld ms", held);
                int was_canceled = canceled;
                canceled = 0;
                stage = 0;
                if (was_canceled) {
                    led_set_logical(GPIO_LED_A, 1, led_saved); /* nothing happens after a cancel */
                } else if (held < BTN_BOUNCE_MS) {
                    led_set_logical(GPIO_LED_A, 1, led_saved);
                } else if (held < BTN_CAM_MS) {
                    led_set_logical(GPIO_LED_A, 1, led_saved);
                    /* A setup-page claim waiting for its owner wins over the
                     * user hook: the tap is the proof of holding the camera.
                     * claim-commit re-checks the file (age, contents) itself. */
                    if (claim_pending && access(claim_pending, F_OK) == 0 &&
                        access(claim_commit, X_OK) == 0) {
                        syslog(LOG_INFO, "short press: confirming the pending setup claim");
                        char *cc[] = { (char *)claim_commit, NULL };
                        spawn_detached(cc);
                    } else if (access("/etc/ws03_button_short.sh", X_OK) == 0) {
                        int rc = system("/etc/ws03_button_short.sh &");
                        (void)rc;
                    }
                } else if (held < BTN_NET_MS) {
                    led_set_logical(GPIO_LED_A, 1, 1);
                    syslog(LOG_INFO, "camera reset: rebooting, Wi-Fi/config kept");
                    wait_audio_done();
                    int rc = system(reboot_cmd);
                    (void)rc;
                } else {
                    led_set_logical(GPIO_LED_A, 1, 1);
                    syslog(LOG_WARNING, "factory + network reset: wiping Wi-Fi and credentials, then rebooting");
                    if (reset_cmd) {
                        int rc = system(reset_cmd);
                        (void)rc;
                    } else if (factory_reset_default(wpa_conf) != 0) {
                        syslog(LOG_ERR, "factory reset aborted: could not clear credentials");
                        play_chime(audio_bin, 3);
                        continue;
                    }
                    sync();
                    wait_audio_done();
                    int rc = system(reboot_cmd);
                    (void)rc;
                }
            }
        }

        /* Drive the LED cue: apply every step whose time has come. */
        if (pat) {
            while (pat_i < pat_n && now - pat_t0 >= pat[pat_i].at_ms) {
                int v = pat[pat_i].val;
                led_set_logical(GPIO_LED_A, 1, v == LEDV_SAVED ? led_saved : v);
                pat_i++;
            }
            if (pat_i >= pat_n) pat = NULL;
        }

        ws03_sleep_ms(BTN_POLL_MS);
    }
    close(fd);
    closelog();
    return 0;
}

/* ---- ws03-pwm ---------------------------------------------------------- */

static int find_pwm_dir(char *out, size_t cap) {
    const char *base = getenv("WS03_PWM_ROOT");
    if (!base || !*base) base = "/sys/class/pwm";
    DIR *d = opendir(base);
    if (!d) return -ENOENT;
    struct dirent *de;
    char chip[512] = {0};
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "pwmchip", 7) == 0) {
            snprintf(chip, sizeof(chip), "%s/%s", base, de->d_name);
            break;
        }
    }
    closedir(d);
    if (!chip[0]) return -ENOENT;
    snprintf(out, cap, "%s/pwm0", chip);
    if (access(out, F_OK) != 0) {
        char ex[560];
        snprintf(ex, sizeof(ex), "%s/export", chip);
        ws03_write_file(ex, "0");
        ws03_sleep_ms(20);
    }
    return (access(out, F_OK) == 0) ? 0 : -ENOENT;
}

static int main_pwm(int argc, char **argv) {
    char pdir[560], attr[600];
    if (find_pwm_dir(pdir, sizeof(pdir)) < 0) {
        printf("{\"ok\":false,\"err\":\"no pwmchip found (load ak_pwm_char.ko)\"}\n");
        return 1;
    }
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        snprintf(attr, sizeof(attr), "%s/enable", pdir);
        long long en = ws03_read_ll(attr, 0);
        snprintf(attr, sizeof(attr), "%s/period", pdir);
        long long per = ws03_read_ll(attr, 0);
        snprintf(attr, sizeof(attr), "%s/duty_cycle", pdir);
        long long duty = ws03_read_ll(attr, 0);
        printf("{\"ok\":true,\"dir\":\"%s\",\"enable\":%lld,\"period_ns\":%lld,\"duty_ns\":%lld}\n",
               pdir, en, per, duty);
        return 0;
    }
    if (strcmp(argv[1], "off") == 0) {
        snprintf(attr, sizeof(attr), "%s/enable", pdir);
        ws03_write_file(attr, "0");
        printf("{\"ok\":true,\"enable\":0}\n");
        return 0;
    }
    int pct = atoi(argv[1]);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    long long period_ns = 1000000LL; /* 1 kHz default for LED/aux dimming */
    snprintf(attr, sizeof(attr), "%s/period", pdir);
    long long cur_p = ws03_read_ll(attr, 0);
    if (cur_p >= 500) period_ns = cur_p;
    else ws03_write_file(attr, "1000000");

    long long duty_ns = period_ns * pct / 100;
    char num[32];
    snprintf(num, sizeof(num), "%lld", duty_ns);
    snprintf(attr, sizeof(attr), "%s/duty_cycle", pdir);
    ws03_write_file(attr, num);
    snprintf(attr, sizeof(attr), "%s/enable", pdir);
    ws03_write_file(attr, pct > 0 ? "1" : "0");
    printf("{\"ok\":true,\"pct\":%d,\"period_ns\":%lld,\"duty_ns\":%lld}\n", pct, period_ns, duty_ns);
    return 0;
}

/* ---- ws03-dnsd --------------------------------------------------------- */

/* Captive DNS for the setup AP only (S95ws03 start_ap). Every standard query
 * for class IN gets an authoritative answer: type A (and ANY) -> the one
 * address given with -a, every other type -> NOERROR with no records, so a
 * client asking AAAA falls back to A instead of waiting. Android, iOS and
 * Windows resolve their connectivity-check host, get the camera, receive the
 * setup page instead of the expected reply, and pop up their "sign in to
 * network" sheet. BusyBox's dnsd is not in this image and answers only names
 * listed in its file, so it could not do this. Not a resolver: nothing is ever
 * forwarded, and there is no upstream on the setup AP anyway.
 *   ws03-dnsd [-a ADDR] [-p PORT]      (defaults 192.168.4.1, 53) */
#define DNS_MAX 512

static int main_dnsd(int argc, char **argv) {
    const char *addr = "192.168.4.1";
    int port = 53;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-a") == 0 && i + 1 < argc) addr = argv[++i];
        else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) port = atoi(argv[++i]);
        else { fprintf(stderr, "Usage: ws03-dnsd [-a ADDR] [-p PORT]\n"); return 64; }
    }
    struct in_addr ans;
    if (inet_pton(AF_INET, addr, &ans) != 1 || port < 1 || port > 65535) {
        fprintf(stderr, "ws03-dnsd: bad address or port\n");
        return 64;
    }
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) { perror("ws03-dnsd: socket"); return 1; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in me;
    memset(&me, 0, sizeof(me));
    me.sin_family = AF_INET;
    me.sin_port = htons((uint16_t)port);
    me.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&me, sizeof(me)) < 0) { perror("ws03-dnsd: bind"); close(s); return 1; }
    openlog("ws03-dnsd", LOG_PID, LOG_DAEMON);
    syslog(LOG_INFO, "captive DNS on port %d: every name -> %s", port, addr);

    unsigned char q[DNS_MAX], r[DNS_MAX];
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(s, q, sizeof(q), 0, (struct sockaddr *)&from, &fl);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (n < 12) continue;
        if (q[2] & 0x80) continue;                   /* a response, not a query */
        if (((q[2] >> 3) & 0x0f) != 0) continue;     /* opcode: standard query only */
        if (q[4] != 0 || q[5] != 1) continue;        /* exactly one question */
        size_t p = 12;
        int ok = 0;
        while (p < (size_t)n) {                      /* QNAME: plain labels only */
            unsigned l = q[p];
            if (l == 0) { p++; ok = 1; break; }
            if (l & 0xc0) break;                     /* no compression in a question */
            p += 1 + l;
        }
        if (!ok || p + 4 > (size_t)n) continue;
        unsigned qtype = ((unsigned)q[p] << 8) | q[p + 1];
        unsigned qclass = ((unsigned)q[p + 2] << 8) | q[p + 3];
        size_t qend = p + 4;
        int give = (qclass == 1) && (qtype == 1 || qtype == 255);
        if (qend + (give ? 16 : 0) > sizeof(r)) continue;
        memcpy(r, q, qend);
        r[2] = 0x84 | (q[2] & 0x01);                 /* QR, AA, keep RD */
        r[3] = 0x00;                                 /* RA 0, RCODE NOERROR */
        r[6] = 0; r[7] = give ? 1 : 0;               /* ANCOUNT */
        r[8] = r[9] = r[10] = r[11] = 0;             /* NSCOUNT, ARCOUNT (EDNS dropped) */
        size_t len = qend;
        if (give) {
            static const unsigned char rr[] = { 0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4 };
            memcpy(r + len, rr, sizeof(rr));          /* name ptr -> question, A IN, TTL 30 */
            len += sizeof(rr);
            memcpy(r + len, &ans.s_addr, 4);
            len += 4;
        }
        sendto(s, r, len, 0, (struct sockaddr *)&from, fl);
    }
    close(s);
    return 1;
}

int main(int argc, char **argv) {
    const char *prog = strrchr(argv[0], '/');
    prog = prog ? prog + 1 : argv[0];
    if (strcmp(prog, "ws03-led") == 0)     return main_led(argc, argv);
    if (strcmp(prog, "ws03-buttond") == 0) return main_buttond(argc, argv);
    if (strcmp(prog, "ws03-pwm") == 0)     return main_pwm(argc, argv);
    if (strcmp(prog, "ws03-dnsd") == 0)    return main_dnsd(argc, argv);
    if (argc >= 2) {
        if (strcmp(argv[1], "led") == 0)     return main_led(argc - 1, argv + 1);
        if (strcmp(argv[1], "buttond") == 0) return main_buttond(argc - 1, argv + 1);
        if (strcmp(argv[1], "pwm") == 0)     return main_pwm(argc - 1, argv + 1);
        if (strcmp(argv[1], "dnsd") == 0)    return main_dnsd(argc - 1, argv + 1);
    }
    fprintf(stderr, "Usage: ws03-io {led|buttond|pwm|dnsd} ...\n");
    return 64;
}
