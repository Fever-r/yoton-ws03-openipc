/* Host test for ws03_wdog.c. The program is #included with WS03_WDOG_TEST so
 * its device and clock seams (wd_open/wd_ioctl/wd_close/wd_sleep) land here:
 * no real /dev/watchdog is ever opened and a "second" costs no time. Each
 * scenario runs in a forked child so the program's statics start clean. */
#define WS03_WDOG_TEST 1
#include "../ws03_wdog.c"
#include <sys/wait.h>

#define MAXEV 4096
static int ev[MAXEV][2]; /* {kind, arg} */
static int nev, g_tick, g_open_fails, g_settimeout_fails, g_t_limit;
static void (*g_script)(int tick);

enum { E_OPEN = 1, E_SET, E_KEEP, E_CLOSE, E_GET };

static void rec(int k, int a)
{
    if (nev < MAXEV) { ev[nev][0] = k; ev[nev][1] = a; nev++; }
}

int wd_open(const char *dev)
{
    (void)dev;
    rec(E_OPEN, 0);
    if (g_open_fails) { errno = ENOENT; return -1; }
    return 100 + nev;
}

int wd_ioctl(int fd, unsigned long req, int *arg)
{
    (void)fd;
    if (req == WDIOC_SETTIMEOUT) {
        rec(E_SET, *arg);
        if (g_settimeout_fails) { errno = EINVAL; return -1; }
        return 0;
    }
    if (req == WDIOC_KEEPALIVE) { rec(E_KEEP, 0); return 0; }
    if (req == WDIOC_GETTIMEOUT) { rec(E_GET, 0); *arg = 60; return 0; }
    errno = ENOTTY;
    return -1;
}

void wd_close(int fd) { (void)fd; rec(E_CLOSE, 0); }

void wd_sleep(void)
{
    g_tick++;
    if (g_script)
        g_script(g_tick);
    if (g_tick > g_t_limit)
        raise(SIGTERM); /* runaway guard: scenarios must end themselves */
}

static int count(int k)
{
    int i, n = 0;
    for (i = 0; i < nev; i++) n += ev[i][0] == k;
    return n;
}

static int g_fail;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "    FAIL line %d: %s\n", __LINE__, #c); g_fail = 1; } } while (0)

static char g_lock[64], g_pid[64];

/* ---- scenarios; each returns via g_fail ---- */
static int run(const char *args[], int n)
{
    return wdog_main(n, (char **)args);
}

static void sc_bad_args(void)
{
    static const char *bad[][5] = {
        { "x", "-T", "0" }, { "x", "-T", "29" }, { "x", "-T", "301" },
        { "x", "-T", "400" }, { "x", "-T", "-1" }, { "x", "-i", "0" },
        { "x", "-T", "60", "-i", "21" }, { "x", "-T", "30", "-i", "11" },
        { "x", "-T", "abc" }, { "x", "-Q" }, { "x", "-T" },
    };
    size_t i;
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        int n = 0;
        while (n < 5 && bad[i][n]) n++;
        nev = 0;
        CHECK(run(bad[i], n) == 2);
        CHECK(nev == 0); /* device never opened */
    }
}

static void sc_good_edges(void)
{
    /* boundary values are accepted: they reach the device */
    static const char *a1[] = { "x", "-T", "30", "-i", "10" };
    static const char *a2[] = { "x", "-T", "300", "-i", "100" };
    g_script = NULL; g_t_limit = 1;
    nev = 0; CHECK(run(a1, 5) == 0); CHECK(count(E_OPEN) == 1);
    nev = 0; g_tick = 0; CHECK(run(a2, 5) == 0); CHECK(count(E_OPEN) == 1);
}

static void sc_arm_and_cadence(void)
{
    static const char *a[] = { "x", "-l", g_lock, "-p", g_pid };
    int i, first_keep = -1, first_set = -1;

    g_script = NULL; g_t_limit = 60; /* 60 simulated seconds, then SIGTERM */
    CHECK(run(a, 5) == 0);
    CHECK(ev[0][0] == E_OPEN);
    for (i = 0; i < nev; i++) {
        if (ev[i][0] == E_SET && first_set < 0) first_set = i;
        if (ev[i][0] == E_KEEP && first_keep < 0) first_keep = i;
    }
    CHECK(first_set == 1 && ev[1][1] == 60);
    CHECK(first_keep > first_set);
    /* default interval 10 s: ticks 10,20,..,60 -> 6 feeds in 60 s */
    CHECK(count(E_KEEP) == 6);
    /* last events: disarm + close */
    CHECK(ev[nev - 2][0] == E_SET && ev[nev - 2][1] == -1);
    CHECK(ev[nev - 1][0] == E_CLOSE);
}

static void sc_cadence_exact(void)
{
    static const char *a[] = { "x", "-T", "60", "-i", "7", "-l", g_lock };
    g_script = NULL; g_t_limit = 50; /* SIGTERM raised in the 51st sleep */
    CHECK(run(a, 7) == 0);
    CHECK(count(E_KEEP) == 7); /* ticks 7,14,...,49 */
}

static void sc_lock_disarm(int tick)
{
    if (tick == 12) { FILE *f = fopen(g_lock, "w"); if (f) fclose(f); }
    if (tick == 30) raise(SIGTERM);
}

static void sc_lock_run(void)
{
    static const char *a[] = { "x", "-l", g_lock };
    int i, set_off = -1;

    g_script = sc_lock_disarm; g_t_limit = 100;
    CHECK(run(a, 3) == 0);
    for (i = 0; i < nev; i++)
        if (ev[i][0] == E_SET && ev[i][1] == -1) { set_off = i; break; }
    CHECK(set_off > 0 && ev[set_off + 1][0] == E_CLOSE);
    /* lock created during tick 12's sleep: no feeds after tick 12 */
    CHECK(count(E_KEEP) == 1); /* only tick 10 */
    CHECK(count(E_OPEN) == 1); /* stayed disarmed, no re-open */
    unlink(g_lock);
}

static void sc_lock_rearm_s(int tick)
{
    if (tick == 12) { FILE *f = fopen(g_lock, "w"); if (f) fclose(f); }
    if (tick == 20) unlink(g_lock);
    if (tick == 40) raise(SIGTERM);
}

static void sc_lock_rearm(void)
{
    static const char *a[] = { "x", "-l", g_lock };
    int i, opens = 0, reopen_set = 0;

    g_script = sc_lock_rearm_s; g_t_limit = 100;
    CHECK(run(a, 3) == 0);
    CHECK(count(E_OPEN) == 2);
    for (i = 0; i < nev; i++) {
        if (ev[i][0] == E_OPEN) opens++;
        if (opens == 2 && ev[i][0] == E_SET && ev[i][1] == 60) reopen_set = 1;
    }
    CHECK(reopen_set);
    /* lock gone at tick 20; re-armed on the 5th quiet check (tick 24) */
    CHECK(count(E_SET) == 4); /* 60, -1(lock), 60(rearm), -1(exit) */
    unlink(g_lock);
}

static void sc_flap_s(int tick)
{
    /* lock vanishes for 4 s then returns: must NOT re-arm */
    if (tick == 12) { FILE *f = fopen(g_lock, "w"); if (f) fclose(f); }
    if (tick == 20) unlink(g_lock);
    if (tick == 24) { FILE *f = fopen(g_lock, "w"); if (f) fclose(f); }
    if (tick == 40) raise(SIGTERM);
}

static void sc_flap(void)
{
    static const char *a[] = { "x", "-l", g_lock };
    g_script = sc_flap_s; g_t_limit = 100;
    CHECK(run(a, 3) == 0);
    CHECK(count(E_OPEN) == 1);
    unlink(g_lock);
}

static void sc_term_s(int tick) { if (tick == 15) raise(SIGTERM); }

static void sc_sig_int_s(int tick) { if (tick == 3) raise(SIGINT); }
static void sc_sig_hup_s(int tick) { if (tick == 3) raise(SIGHUP); }

static void sc_int_hup(void)
{
    static const char *a[] = { "x", "-l", g_lock, "-p", g_pid };
    void (*scripts[])(int) = { sc_sig_int_s, sc_sig_hup_s };
    int k;
    for (k = 0; k < 2; k++) {
        nev = 0; g_tick = 0; g_script = scripts[k]; g_t_limit = 1000;
        CHECK(run(a, 5) == 0);
        CHECK(ev[nev - 2][0] == E_SET && ev[nev - 2][1] == -1);
        CHECK(ev[nev - 1][0] == E_CLOSE);
        CHECK(access(g_pid, F_OK) != 0);
        CHECK(count(E_KEEP) == 0);
    }
}

static void sc_term_pid(void)
{
    static const char *a[] = { "x", "-l", g_lock, "-p", g_pid };
    g_script = sc_term_s; g_t_limit = 1000;
    CHECK(run(a, 5) == 0);
    CHECK(access(g_pid, F_OK) != 0);
    CHECK(ev[nev - 2][0] == E_SET && ev[nev - 2][1] == -1);
    CHECK(ev[nev - 1][0] == E_CLOSE);
}

static void sc_pidfile_written(int tick)
{
    if (tick == 2) {
        FILE *f = fopen(g_pid, "r");
        int p = 0;
        if (f) { if (fscanf(f, "%d", &p) != 1) p = 0; fclose(f); }
        if (p != (int)getpid()) g_fail = 1;
        raise(SIGTERM);
    }
}

static void sc_pid_content(void)
{
    static const char *a[] = { "x", "-l", g_lock, "-p", g_pid };
    g_script = sc_pidfile_written; g_t_limit = 100;
    CHECK(run(a, 5) == 0);
}

static void sc_settimeout_fail(void)
{
    static const char *a[] = { "x", "-l", g_lock, "-p", g_pid };
    g_settimeout_fails = 1;
    CHECK(run(a, 5) == 1);
    /* open, SETTIMEOUT(60) fails, disarm SETTIMEOUT(-1) (also fails here,
     * but is attempted), close; never any keepalive; pidfile removed */
    CHECK(ev[0][0] == E_OPEN);
    CHECK(ev[1][0] == E_SET && ev[1][1] == 60);
    CHECK(ev[2][0] == E_SET && ev[2][1] == -1);
    CHECK(ev[3][0] == E_CLOSE);
    CHECK(count(E_KEEP) == 0);
    CHECK(access(g_pid, F_OK) != 0);
}

static void sc_open_fail(void)
{
    static const char *a[] = { "x" };
    g_open_fails = 1;
    CHECK(run(a, 1) == 1);
    CHECK(count(E_SET) == 0);
}

static void sc_disarm(void)
{
    static const char *a[] = { "x", "--disarm", "-d", "/nonexistent/fake" };
    CHECK(run(a, 4) == 0);
    CHECK(nev == 3);
    CHECK(ev[0][0] == E_OPEN);
    CHECK(ev[1][0] == E_SET && ev[1][1] == -1);
    CHECK(ev[2][0] == E_CLOSE);
}

/* Lock already present at start: the device must not be opened (opening
 * arms it) until the lock has been gone REARM_QUIET seconds. */
static void sc_lock_at_start_s(int tick)
{
    if (tick == 10) unlink(g_lock);
    if (tick == 20) raise(SIGTERM);
}

static void sc_lock_at_start(void)
{
    static const char *a[] = { "x", "-l", g_lock };
    FILE *f = fopen(g_lock, "w");
    int i, first_open = -1;

    if (f) fclose(f);
    g_script = sc_lock_at_start_s; g_t_limit = 100;
    CHECK(run(a, 3) == 0);
    for (i = 0; i < nev; i++)
        if (ev[i][0] == E_OPEN) { first_open = i; break; }
    CHECK(count(E_OPEN) == 1);
    CHECK(first_open == 0 && ev[1][0] == E_SET && ev[1][1] == 60);
    /* lock gone during tick 10's sleep: quiet ticks 10..14, armed at 14 */
    CHECK(g_tick == 20);
    unlink(g_lock);
}

static void sc_disarm_failure(void)
{
    static const char *a[] = { "x", "--disarm" };
    g_settimeout_fails = 1;
    CHECK(run(a, 2) == 1);
    CHECK(nev == 3 && ev[1][0] == E_SET && ev[1][1] == -1 && ev[2][0] == E_CLOSE);
}

static void sc_arm_order(void)
{
    static const char *a[] = { "x", "-l", g_lock };
    g_script = NULL; g_t_limit = 25;
    CHECK(run(a, 3) == 0);
    CHECK(ev[0][0] == E_OPEN && ev[1][0] == E_SET && ev[1][1] == 60);
    CHECK(count(E_KEEP) == 2);
}

struct sc { const char *name; void (*fn)(void); };

int main(void)
{
    static const struct sc scs[] = {
        { "arg validation: T/i out of range -> exit 2, device never opened", sc_bad_args },
        { "boundary T=30,i=10 and T=300,i=100 accepted", sc_good_edges },
        { "arm order: open, SETTIMEOUT(60), then keepalives; exit disarms", sc_arm_order },
        { "keepalive cadence default 60 s run", sc_arm_and_cadence },
        { "keepalive cadence exact (i=7 -> 7 feeds in 50 s)", sc_cadence_exact },
        { "lockfile -> SETTIMEOUT(-1) then close, feeding stops", sc_lock_run },
        { "lockfile removed 5 s -> re-open + SETTIMEOUT(T)", sc_lock_rearm },
        { "lockfile gone only 4 s then back -> no re-arm", sc_flap },
        { "lockfile present at start -> device not opened until lock gone 5 s", sc_lock_at_start },
        { "SIGINT / SIGHUP -> disarm + close + pidfile removed + exit 0", sc_int_hup },
        { "SIGTERM -> SETTIMEOUT(-1) + close + pidfile removed + exit 0", sc_term_pid },
        { "pidfile holds own pid while running", sc_pid_content },
        { "SETTIMEOUT failure -> disarm + close + exit 1, no keepalive", sc_settimeout_fail },
        { "open failure -> exit 1", sc_open_fail },
        { "--disarm -> open, SETTIMEOUT(-1), close", sc_disarm },
        { "--disarm error is not reported as success", sc_disarm_failure },
    };
    size_t i;
    int pass = 0, total = (int)(sizeof scs / sizeof scs[0]);

    snprintf(g_lock, sizeof g_lock, "/tmp/wdtest_lock_%d", (int)getpid());
    snprintf(g_pid, sizeof g_pid, "/tmp/wdtest_pid_%d", (int)getpid());

    for (i = 0; i < sizeof scs / sizeof scs[0]; i++) {
        pid_t p;
        int st = 0;

        unlink(g_lock); unlink(g_pid);
        fflush(NULL);
        p = fork();
        if (p == 0) {
            nev = 0; g_tick = 0; g_fail = 0;
            scs[i].fn();
            _exit(g_fail ? 1 : 0);
        }
        waitpid(p, &st, 0);
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            pass++;
            printf("ok   %s\n", scs[i].name);
        } else {
            printf("FAIL %s\n", scs[i].name);
        }
    }
    unlink(g_lock); unlink(g_pid);
    printf("%d/%d passed\n", pass, total);
    return pass == total ? 0 : 1;
}
