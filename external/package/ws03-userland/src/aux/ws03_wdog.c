/* SPDX-License-Identifier: MIT
 * ws03_wdog.c - hardware watchdog feeder for the Anyka AK3918AV130 (ak_top_wdt).
 *
 * Why this exists: in the 12 h soak the unit dropped off the LAN and nothing
 * brought it back; a kernel panic or a hung userland leaves the camera down
 * until someone power-cycles it. The SoC watchdog turns that into a reboot.
 *
 * Why not BusyBox `watchdog`: this driver treats write() of ANY byte as a feed
 * that re-arms the counter with the device-tree default (def_heartbeat = 10 s),
 * not with the value given to WDIOC_SETTIMEOUT, and the 'V' magic character
 * does not disarm it. `watchdog -T 60` feeds by write() every 30 s, so the
 * camera would reset ~10 s after its first feed: a boot loop. The only
 * feed that honours a longer timeout is the WDIOC_KEEPALIVE ioctl, so this
 * program never calls write() on the device.
 *
 * Host-verified candidate only, not installed: sysupgrade can record the
 * holder before this daemon sees its lock, then reopen the device in the
 * flash phase. Its write-based keeper would use the 10 s timeout again.
 * For a future coordinated handoff, SETTIMEOUT(-1) disarms explicitly with
 * nowayout. Closing alone does not. The candidate waits five quiet seconds
 * after a lock disappears before it tries to arm again.
 *
 * The driver has no lower bound on SETTIMEOUT (0 or other negatives program
 * garbage), so every value is validated here before the device is opened.
 *
 * Usage: ws03-wdog [-d dev] [-T timeout_s] [-i interval_s] [-l lockfile]
 *                  [-p pidfile]
 *        ws03-wdog --disarm [-d dev]
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include <linux/watchdog.h>

#define DEF_DEV   "/dev/watchdog"
#define DEF_LOCK  "/tmp/sysupgrade.lock"
#define DEF_T     60
#define DEF_I     10
#define MIN_T     30
#define MAX_T     300   /* driver caps at 357 s; stay well under */
#define REARM_QUIET 5   /* lock-free seconds before re-arming */

#ifdef WS03_WDOG_TEST
/* The test build supplies these, so no real device or clock is touched. */
int wd_open(const char *dev);
int wd_ioctl(int fd, unsigned long req, int *arg);
void wd_close(int fd);
void wd_sleep(void);
#else
static int wd_open(const char *dev)
{
    return open(dev, O_WRONLY | O_CLOEXEC);
}

static int wd_ioctl(int fd, unsigned long req, int *arg)
{
    return ioctl(fd, req, arg);
}

static void wd_close(int fd)
{
    close(fd);
}

static void wd_sleep(void)
{
    /* 1 s slice, so a lock or signal is acted on within ~1 s. EINTR from a
     * signal just ends the slice early; the loop sees the flag next. */
    struct timespec ts = { 1, 0 };
    nanosleep(&ts, NULL);
}
#endif

static volatile sig_atomic_t g_sig;
static const char *g_pidfile;
static int g_fd = -1;

static void on_signal(int s)
{
    g_sig = s;
}

static void logf_(int prio, const char *fmt, ...)
{
    va_list ap;
    char buf[200];

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
#ifndef WS03_WDOG_TEST
    syslog(prio, "%s", buf);
    fprintf(stderr, "ws03-wdog: %s\n", buf);
#else
    (void)prio;
#endif
}

static void usage(void)
{
#ifdef WS03_WDOG_TEST
    return;
#endif
    fprintf(stderr,
        "usage: ws03-wdog [-d dev] [-T timeout_s(%d..%d, def %d)]\n"
        "                 [-i interval_s(1..T/3, def %d)] [-l lockfile] [-p pidfile]\n"
        "       ws03-wdog --disarm [-d dev]\n",
        MIN_T, MAX_T, DEF_T, DEF_I);
}

static int parse_int(const char *s, int *out)
{
    char *end;
    long v;

    errno = 0;
    v = strtol(s, &end, 10);
    if (errno || end == s || *end || v < -100000 || v > 100000)
        return -1;
    *out = (int)v;
    return 0;
}

/* Stop the hardware. SETTIMEOUT(-1) is what disarms with nowayout. */
static int disarm(int fd)
{
    int off = -1;

    if (wd_ioctl(fd, WDIOC_SETTIMEOUT, &off) < 0) {
        logf_(LOG_ERR, "disarm failed: %s", strerror(errno));
        return -1;
    }
    return 0;
}

/* Open (which arms at the 10 s DT default) and immediately set our timeout.
 * If that fails, never leave it armed with nobody feeding. */
static int arm(const char *dev, int t)
{
    int fd = wd_open(dev);
    int tt = t;

    if (fd < 0) {
        logf_(LOG_ERR, "open %s: %s", dev, strerror(errno));
        return -1;
    }
    if (wd_ioctl(fd, WDIOC_SETTIMEOUT, &tt) < 0) {
        logf_(LOG_ERR, "WDIOC_SETTIMEOUT(%d): %s", t, strerror(errno));
        disarm(fd);
        wd_close(fd);
        return -1;
    }
    tt = 0;
    if (wd_ioctl(fd, WDIOC_GETTIMEOUT, &tt) == 0)
        logf_(LOG_INFO, "driver reports timeout %d s", tt);
    return fd;
}

static int do_disarm(const char *dev)
{
    int fd = wd_open(dev);
    int rc;

    if (fd < 0) {
        logf_(LOG_ERR, "open %s: %s", dev, strerror(errno));
        return 1;
    }
    rc = disarm(fd);
    wd_close(fd);
    if (rc < 0)
        return 1;
    logf_(LOG_INFO, "hardware watchdog disarmed");
    return 0;
}

static int lock_present(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0;
}

static void cleanup_pid(void)
{
    if (g_pidfile)
        unlink(g_pidfile);
}

int wdog_main(int argc, char **argv)
{
    const char *dev = DEF_DEV, *lock = DEF_LOCK;
    int t = DEF_T, iv = DEF_I, do_off = 0, i, ticks = 0, quiet = 0;
    struct sigaction sa;

    g_sig = 0;
    g_pidfile = NULL;
    g_fd = -1;

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        int has_val = i + 1 < argc;

        if (!strcmp(a, "--disarm")) {
            do_off = 1;
        } else if (!strcmp(a, "-d") && has_val) {
            dev = argv[++i];
        } else if (!strcmp(a, "-l") && has_val) {
            lock = argv[++i];
        } else if (!strcmp(a, "-p") && has_val) {
            g_pidfile = argv[++i];
        } else if (!strcmp(a, "-T") && has_val) {
            if (parse_int(argv[++i], &t)) { usage(); return 2; }
        } else if (!strcmp(a, "-i") && has_val) {
            if (parse_int(argv[++i], &iv)) { usage(); return 2; }
        } else {
            usage();
            return 2;
        }
    }

    if (do_off)
        return do_disarm(dev);

    /* Reject before the device is opened: opening arms the hardware. */
    if (t < MIN_T || t > MAX_T || iv < 1 || iv > t / 3) {
        usage();
        return 2;
    }

    /* Best effort: a feeder that pages in from flash could miss a feed. */
    if (mlockall(MCL_CURRENT | MCL_FUTURE) < 0)
        logf_(LOG_WARNING, "mlockall: %s", strerror(errno));

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    if (g_pidfile) {
        FILE *f = fopen(g_pidfile, "w");

        if (f) {
            fprintf(f, "%d\n", (int)getpid());
            fclose(f);
        } else {
            logf_(LOG_WARNING, "pidfile %s: %s", g_pidfile, strerror(errno));
        }
    }

    /* Started while an upgrade holds the lock (S95ws03 start run by hand
     * mid-OTA): opening alone would arm the hardware, so wait disarmed and
     * let the loop arm once the lock has been gone REARM_QUIET seconds. */
    if (lock_present(lock)) {
        logf_(LOG_NOTICE, "sysupgrade lock present: not arming yet");
    } else {
        g_fd = arm(dev, t);
        if (g_fd < 0) {
            cleanup_pid();
            return 1;
        }
        logf_(LOG_INFO, "armed: timeout %d s, feed every %d s", t, iv);
    }

    for (;;) {
        wd_sleep();
        if (g_sig)
            break;

        if (lock_present(lock)) {
            quiet = 0;
            if (g_fd >= 0) {
                if (disarm(g_fd) < 0) {
                    wd_close(g_fd);
                    cleanup_pid();
                    return 1;
                }
                wd_close(g_fd);
                g_fd = -1;
                logf_(LOG_NOTICE,
                      "sysupgrade lock seen: hardware watchdog disarmed");
            }
            continue;
        }

        if (g_fd < 0) {
            if (++quiet >= REARM_QUIET) {
                g_fd = arm(dev, t);
                if (g_fd < 0) {
                    cleanup_pid();
                    return 1;
                }
                ticks = 0;
                quiet = 0;
                logf_(LOG_NOTICE, "lock gone: re-armed, timeout %d s", t);
            }
            continue;
        }

        if (++ticks >= iv) {
            int dummy = 0;

            ticks = 0;
            if (wd_ioctl(g_fd, WDIOC_KEEPALIVE, &dummy) < 0)
                logf_(LOG_ERR, "WDIOC_KEEPALIVE: %s", strerror(errno));
        }
    }

    logf_(LOG_NOTICE, "signal %d: disarming and exiting", (int)g_sig);
    if (g_fd >= 0) {
        int rc = disarm(g_fd);
        wd_close(g_fd);
        g_fd = -1;
        if (rc < 0) {
            cleanup_pid();
            return 1;
        }
    }
    cleanup_pid();
    return 0;
}

#ifndef WS03_WDOG_TEST
int main(int argc, char **argv)
{
    openlog("ws03-wdog", LOG_PID, LOG_DAEMON);
    return wdog_main(argc, argv);
}
#endif
