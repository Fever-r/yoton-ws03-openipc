#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

#include "ak_ioctls.h"
#include "isp.h"
#include "ak_rtsp.h"
#include "ae.h"

#define AE_TICK_US      66000
#define AE_WINDOW_TICKS 15

static volatile int g_ae_running;
static pthread_t    g_ae_tid;
/* Same rule as night.c: do not join a thread that was never created.
 * ae_start() runs after VI setup, so a VI 0x101 failure reaches ae_stop()
 * with g_ae_tid still zero. On musl that join is a SIGSEGV. */
static int          g_ae_started;

static volatile int      g_last_lum      = -1;
static volatile uint32_t g_last_hw_exp   = 0;
static volatile uint32_t g_last_hw_sgain = 0;
static volatile uint32_t g_last_hw_isp   = 0;

int ae_get_last_stats(int *lum, uint32_t *hw_exp, uint32_t *hw_sgain, uint32_t *hw_isp)
{
    if (g_last_lum < 0) return -1;
    *lum      = g_last_lum;
    *hw_exp   = g_last_hw_exp;
    *hw_sgain = g_last_hw_sgain;
    *hw_isp   = g_last_hw_isp;
    return 0;
}

void ae_report_stats(int lum, uint32_t hw_exp, uint32_t hw_sgain, uint32_t hw_isp)
{
    g_last_lum      = lum;
    g_last_hw_exp   = hw_exp;
    g_last_hw_sgain = hw_sgain;
    g_last_hw_isp   = hw_isp;
}

/* Start from the SC4336/60 Hz ceiling for the static initializer.
 * ae_init_isp_params() uses the selected sensor and configured rate instead.
 * Logging stays off by default to avoid filling RAM-backed /tmp. */
static ae_tuning_t g_tuning = {
    .stable_range = 4,
    .hold_range   = 4,
    .speed        = 7,
    .exp_max      = (SENSOR_LINE_RATE_SC4336 + ENC_FPS / 2) / ENC_FPS
                    - SENSOR_EXP_MARGIN,
    .enabled      = 1,
    .log_enabled  = 0,
};

/* Three writers: control.c (SET ae.*), night.c set_frame_rate() (exp_max) and
 * ae_init_isp_params() at boot; readers include the AE thread itself.  A
 * ~24-byte copy is not atomic on ARMv5, so every access goes through here. */
static pthread_mutex_t g_tuning_lock = PTHREAD_MUTEX_INITIALIZER;

void ae_set_log_enabled(int on)
{
    pthread_mutex_lock(&g_tuning_lock);
    g_tuning.log_enabled = on ? 1 : 0;
    pthread_mutex_unlock(&g_tuning_lock);
}

void ae_get_tuning(ae_tuning_t *out)
{
    pthread_mutex_lock(&g_tuning_lock);
    *out = g_tuning;
    pthread_mutex_unlock(&g_tuning_lock);
}

int ae_set_tuning(const ae_tuning_t *in)
{
    ae_tuning_t t;
    pthread_mutex_lock(&g_tuning_lock);
    g_tuning = *in;
    t = g_tuning;
    pthread_mutex_unlock(&g_tuning_lock);

    /* A local buffer, not a file-scope static: this GET-modify-SET also runs
     * from the night thread (set_frame_rate) while ae_init_isp_params() and
     * the control thread's brightness SET can be in the same ioctls. */
    uint32_t expo[0x720 / sizeof(uint32_t)];
    memset(expo, 0, sizeof(expo));
    isp_expo_lock();
    if (isp_tunnel(ISP_INNER_GET_EXPOSURE, expo) != 0) {
        isp_expo_unlock();
        return -1;
    }
    uint32_t *pub = expo + 7;   /* public AE attr starts at payload +0x1c */
    /* ak_isp_drv.h:633-634: word 0 is the ceiling; word 1 is the
     * minimum. Preserve the minimum so AE can use shorter exposures. */
    pub[0]  = (uint32_t)t.exp_max;
    /* GPL kernel include/plat-anyka/ak_isp_drv.h:632-641:
     * AK_ISP_AE_ATTR.exp_step is its ninth T_U32 (+0x20, pub[8]).
     * ak_isp 1.0.16 confirms payload +0x3c: .text 0x2e2a4 reads it,
     * and 0x2dbec-0x2dc18 uses it to quantize exposure. Restore this
     * half-cycle step on every write, including profile reloads. */
    pub[8]  = (uint32_t)mains_exp_step(g_sensor_line_rate, g_mains_hz);
    pub[9]  = (uint32_t)t.stable_range;
    pub[10] = (uint32_t)t.hold_range;
    pub[11] = (uint32_t)t.speed;
    int rc = isp_tunnel(ISP_INNER_SET_EXPOSURE, expo);
    isp_expo_unlock();
    return rc;
}

int ae_init_isp_params(void)
{
    uint32_t expo[0x720 / sizeof(uint32_t)];
    memset(expo, 0, sizeof(expo));
    if (isp_tunnel(ISP_INNER_GET_EXPOSURE, expo) != 0) {
        fprintf(stderr, "[ae] get_exposure_attr failed\n");
        return -1;
    }
    uint32_t *pub = expo + 7;
    printf("[ae] init: priv[exp=%u type=%u sgain=%u] pub[emax=%u emin=%u]\n",
           expo[1], expo[2], expo[3], pub[0], pub[1]);

    int day_fps = g_cfg_fps;
    int day_vts = SENSOR_VTS(day_fps);

    ae_tuning_t t;
    ae_get_tuning(&t);
    t.exp_max = day_vts - g_sensor_profile->exp_margin;

    if (ae_set_tuning(&t) != 0) {
        fprintf(stderr, "[ae] set_exposure_attr failed\n");
        return -1;
    }

    memset(expo, 0, sizeof(expo));
    if (isp_tunnel(ISP_INNER_GET_EXPOSURE, expo) == 0) {
        printf("[ae] readback: pub[emax=%u emin=%u step=%u stable_range=%u hold_range=%u speed=%u]\n",
               pub[0], pub[1], pub[8], pub[9], pub[10], pub[11]);
    }

    /* WS03 v2: Keep native sensor_isp.conf AWB calibration active at boot instead of
     * overriding with GC20C3's manual (460,256,504) gains. Manual WB stays available via :8091. */
    if (isp_set_frame_rate(day_fps, day_vts) == 0) {
        printf("[ae] SET_FRAME_RATE OK (%dfps, vts=%d)\n", day_fps, day_vts);
        printf("[ae] SET_SENSOR_FPS OK (%dfps)\n", day_fps);
    }

    isp_reapply_awb_ex();

    /* The 3D-NR reference buffer is requested by isp_3dnr_ref_setup() (called from
     * main() before isp_pipeline_init()) with the full 24-byte struct. The old
     * 8-byte ISP_INNER_3D_NR_REF call here let ak_isp re-allocate that buffer from
     * the stack bytes that follow nr_ref, so it must not be sent again. */

    return 0;
}

static void *ae_loop(void *arg)
{
    uint8_t  run_info[36];
    static uint8_t expo[0x720];
    int      tick = 0;

    int      win_n = 0;
    int      lum_min = 256, lum_max = -1, lum_last = -1, lum_prev = -1;
    uint32_t exp_min = 0xffffffffu, exp_max = 0;
    int      reversals = 0;
    int      dir = 0;

    (void)arg;
    ae_tuning_t t0;
    ae_get_tuning(&t0);
    printf("[ae] hardware AE tick started (~15Hz GET_EXPOSURE, log=%d)\n", t0.log_enabled);

    while (g_ae_running) {
        usleep(AE_TICK_US);
        /* One locked snapshot per tick: g_tuning is written by the control
         * thread and by night.c's set_frame_rate(). */
        ae_tuning_t t;
        ae_get_tuning(&t);
        if (!t.enabled) continue;

        memset(expo, 0, sizeof(expo));
        if (isp_tunnel(ISP_INNER_GET_EXPOSURE, expo) != 0) continue;

        memset(run_info, 0, sizeof(run_info));
        if (isp_tunnel(ISP_INNER_GET_AE_RUN_INFO, run_info) != 0) continue;

        int      lum      = run_info[0];
        uint32_t hw_exp   = *(uint32_t *)(run_info + 4);   /* current_a_gain */
        uint32_t hw_sgain = *(uint32_t *)(run_info + 8);
        uint32_t hw_isp   = *(uint32_t *)(run_info + 12);

        ae_report_stats(lum, hw_exp, hw_sgain, hw_isp);

        if (lum < lum_min) lum_min = lum;
        if (lum > lum_max) lum_max = lum;
        if (hw_exp < exp_min) exp_min = hw_exp;
        if (hw_exp > exp_max) exp_max = hw_exp;
        lum_last = lum;

        if (lum_prev >= 0 && lum != lum_prev) {
            int new_dir = (lum > lum_prev) ? 1 : -1;
            if (dir != 0 && new_dir != dir) reversals++;
            dir = new_dir;
        }
        lum_prev = lum;
        win_n++;

        if (++tick < AE_WINDOW_TICKS) continue;
        tick = 0;

        if (t.log_enabled) {
            uint32_t priv_exp = ((uint32_t *)expo)[1];
            printf("[ae] window n=%2d  lum[min=%3d max=%3d last=%3d]  "
                   "hw_exp[min=%5u max=%5u]  reversals=%d  sgain=%.1fx isp=%.1fx priv_exp=%u%s\n",
                   win_n, lum_min, lum_max, lum_last, exp_min, exp_max, reversals,
                   hw_sgain/256.0f, hw_isp/256.0f, priv_exp,
                   (reversals >= 4 || lum_max - lum_min >= 100) ? "  <-- HUNTING" : "");
        }

        win_n = 0; lum_min = 256; lum_max = -1; lum_prev = -1;
        exp_min = 0xffffffffu; exp_max = 0; reversals = 0; dir = 0;
    }

    printf("[ae] hardware AE tick stopped\n");
    return NULL;
}

int ae_start(void)
{
    g_ae_running = 1;
    if (pthread_create(&g_ae_tid, NULL, ae_loop, NULL) != 0) {
        perror("[ae] pthread_create");
        g_ae_running = 0;
        return -1;
    }
    g_ae_started = 1;
    return 0;
}

void ae_stop(void)
{
    if (!g_ae_started) return;
    g_ae_running = 0;
    pthread_join(g_ae_tid, NULL);
    g_ae_started = 0;
}
