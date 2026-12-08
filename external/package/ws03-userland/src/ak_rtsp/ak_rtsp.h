#pragma once
/* Shared constants, device paths, and global state for ak_rtsp v2 (WS03). */

#include <stdint.h>
#include <stdbool.h>
#include <sys/mman.h>

/* -------------------------------------------------------------------------
 * Device paths
 * ------------------------------------------------------------------------- */
#define DEV_ISP          "/dev/isp-param-0"
#define DEV_SUBDEV       "/dev/v4l-subdev0"
#define DEV_VIDEO_MAIN   "/dev/video-0-0"
#define DEV_VIDEO_SUB    "/dev/video-0-1"
#define DEV_VIDEO_TD     "/dev/video-0-2"
#define DEV_VENC         "/dev/venc"
#define DEV_VENC_CHN0    "/dev/venc-chn0"
#define DEV_VENC_CHN1    "/dev/venc-chn1"
/* ISP tuning file lookup, in this order (isp.c isp_conf_path()):
 *   1. /tmp/sensor_isp.conf      explicit live override
 *   2. g_sensor_profile->isp_conf_path  per-sensor drop-in (/etc/sensor/isp_<sensor>.conf)
 *   3. the generic profile shipped in /etc/sensor by the ws03-userland package
 *   4. the old generic name an earlier image used
 * A standalone image without a per-sensor file uses (3). */
#define SENSOR_ISP_CONF          "/tmp/sensor_isp.conf"
#define SENSOR_ISP_CONF_BUNDLED  "/etc/sensor/isp_sc2331x_mipi_2lane_av130_tri_fsync.conf"
#define SENSOR_ISP_CONF_LEGACY   "/etc/sensor/sensor_isp.conf"
#define DEV_PCM_CAPTURE  "/dev/pcmC0D0c"
#define DEV_PCM_PLAYBACK "/dev/pcmC0D0p"
#define DEV_PCM_LOOPBACK "/dev/pcmC0D0l"

/* -------------------------------------------------------------------------
 * Main & Sub channel encoding parameters (WS03: SC4336 or SC3336, 2304x1296)
 * ------------------------------------------------------------------------- */
#define ENC_WIDTH        2304
#define ENC_HEIGHT       1296
/* Sensor timing of the GPL sensor_sc4336 1.0.0 built-in mode: 112 MHz pixel
 * clock (126 MHz design x 24/27 MHz MCLK, measured) / 2800-pixel lines =
 * 40000 lines/s. VTS = 40000 / fps, rounded like the driver's
 * DIV_ROUND_CLOSEST: 15 fps -> 2667, 10 fps -> 4000, 25 fps -> 1600,
 * 30 fps -> 1333 (only in the 1296-row crop). Max exposure is VTS - 8
 * lines. Full 1440-row readout is capped at 25 fps. */
/* The SC3336 module (sensor_sc3336 1.0.0, OpenIPC/openingenic T31 timing:
 * 51 MHz timing clock / HTS 1250) runs 40800 lines/s: 30 fps -> VTS 1360,
 * 24 fps -> 1700. main() picks the rate from the sensor module that
 * load_anyka loaded, before anything uses SENSOR_VTS(). */
#define SENSOR_LINE_RATE_SC4336 40000
#define SENSOR_LINE_RATE_SC3336 40800
extern int g_sensor_line_rate;
extern int g_sensor_in_w;
extern int g_sensor_in_h;
#define SC4336_FULL_WIDTH   2560
#define SC4336_FULL_HEIGHT  1440
#define SENSOR_FULL_MAX_FPS 25
#define SENSOR_CROP_MAX_FPS 30
/* Compile-time fallback for the AE ceiling margin, used by code that runs
 * before the active profile exists (ae.c's static default, isp.c's clamp).
 * night.c uses g_sensor_profile->exp_margin, which is 8 for both rows. */
#define SENSOR_EXP_MARGIN 8
static inline int sensor_vts(int line_rate, int fps)
{
    return (line_rate + fps / 2) / fps;
}
#define SENSOR_VTS(fps) sensor_vts(g_sensor_line_rate, (fps))

/* -------------------------------------------------------------------------
 * Per-sensor tuning profile (stage 9 / ov9 v1 prep)
 *
 * SC4336 and SC3336 differ in timing (40000 vs 40800 lines/s) and are
 * calibrated separately, so every number that may need an independent value
 * lives in one read-only row. main() selects the active row from the sensor
 * module the board loaded, before anything calls SENSOR_VTS(); GET/LIST/
 * ws03ctl expose name, line rate and the ISP file that was resolved.
 *
 *   default_flip/default_mirror  applied once on startup when non-zero
 *   isp_conf_path                tried by isp_conf_path() before the bundled
 *                                generic profile, so a per-sensor tuning file
 *                                dropped in /etc/sensor needs no rebuild
 *   night_exp_pct, night_ir_fp_*, night_colour_*
 *                                seed night.c's published defaults, so an
 *                                SC3336 calibration is one edited row and
 *                                never changes SC4336
 *
 *   audio                        audio DSP profile (audio_dsp.h): which fixed
 *                                tones to notch, the expander threshold and
 *                                floor, the analog mic gain. main() hands it
 *                                to audio_apply_profile() before control_start()
 *                                so the audio.* keys start from this row; a
 *                                NULL row falls back to the SC3336 (ov13) chain
 *
 * Neither /etc/sensor/isp_sc4336.conf nor isp_sc3336.conf is installed today:
 * both rows fall through to the bundled SC2331X profile until one is placed.
 * ------------------------------------------------------------------------- */
struct audio_profile;
typedef struct {
    const char *name;                /* "sc4336" / "sc3336"                     */
    int         line_rate;           /* sensor lines per second                 */
    int         exp_margin;          /* VTS lines the driver keeps from AE      */
    int         default_flip;        /* applied at startup when non-zero        */
    int         default_mirror;
    const char *isp_conf_path;       /* per-sensor tuning file (may not exist)  */
    int         night_exp_pct;       /* night.exp_pct default                   */
    int         night_ir_fp_rg_milli;/* night.ir_fp_rg default (milli)          */
    int         night_ir_fp_bg_milli;/* night.ir_fp_bg default (milli)          */
    int         night_colour_block_dist_milli; /* night.color_block_dist default */
    int         night_colour_day_pct;          /* night.color_day_pct default    */
    const struct audio_profile *audio;         /* audio DSP row (audio_dsp.h)    */
} SensorProfile;

extern const SensorProfile  g_sensor_profile_sc4336;
extern const SensorProfile  g_sensor_profile_sc3336;
/* Active row, set in main() before control_start() and never NULL. */
extern const SensorProfile *g_sensor_profile;

/* Match frame periods to whole half-cycles of mains lighting. 60 Hz: 30 fps
 * by day (4 half-cycles) and 24 fps at night (5 half-cycles, +25% light).
 * 50 Hz: 25 fps day and night (4 half-cycles). Keep the two-second default
 * GOP and the existing RC settings. */
#define MAINS_DEFAULT_HZ 60
#define ENC_FPS          30
#define ENC_GOP          60
#define NIGHT_FPS_60HZ   24
#define ENC_VENC_SIZE    1119744
#define ENC_RING_SIZE    4120384

#define SUB_ENC_WIDTH    640
#define SUB_ENC_HEIGHT   360
#define SUB_VENC_SIZE    393216   /* 384 KB ext bitstream ring for 640x360 */
#define SUB_RING_SIZE    1572864  /* fallback DMA ring size */

#define VI_BUF_COUNT     1
#define RTSP_SERVER_PORT 554

/* Runtime startup config (defined in main.c) */
extern int g_mains_hz;
extern int g_cfg_fps;
extern int g_cfg_gop;
static inline int mains_fps(int mains_hz)
{
    return mains_hz == 50 ? 25 : ENC_FPS;
}
static inline int mains_exp_step(int line_rate, int mains_hz)
{
    int half_cycles_per_sec = 2 * mains_hz;
    return (line_rate + half_cycles_per_sec / 2) / half_cycles_per_sec;
}
/* Default day rate when --fps is not given. A sensor that cannot reach the
 * mains rate (sensor_sc4336 full_res=1: 25 fps max) gets 24 fps on 60 Hz,
 * not 25, which would beat against the 120 Hz flicker at 5 Hz. */
static inline int mains_startup_fps(int mains_hz, int sensor_max_fps)
{
    int fps = mains_fps(mains_hz);
    if (fps <= sensor_max_fps)
        return fps;
    return mains_hz == 60 && NIGHT_FPS_60HZ <= sensor_max_fps
               ? NIGHT_FPS_60HZ : sensor_max_fps;
}
static inline int video_fps_for_mode(int configured_fps, int is_night)
{
    /* Above 25 fps (30 on 60 Hz) night drops to 24: 5 half-cycles of 60 Hz
     * per frame and a longer exposure ceiling. 25 and below stay unified. */
    return is_night && configured_fps > SENSOR_FULL_MAX_FPS ? NIGHT_FPS_60HZ
                                                            : configured_fps;
}
extern int g_cfg_kbps;
extern int g_cfg_sub_kbps;
extern int g_cfg_enable_sub;
extern int g_cfg_enable_audio;
extern int g_cfg_audio_peer_pb;
/* VENC RC overrides: -1 = use the built-in default (see venc.c) */
extern int g_cfg_initqp;
extern int g_cfg_idrmax;
extern int g_cfg_delta;
extern int g_cfg_minqp;
extern int g_cfg_rcmode;
extern int g_cfg_maxqp;
extern int g_cfg_tx_nal_yield;
extern int g_cfg_sndbuf;
extern int g_cfg_notsent_lowat;
/* Stage 6c/6d VENC hardware levers (ak_ioctls.h).  Every one of them defaults
 * to the shipped behaviour or to "off", so a plain boot is unchanged; they
 * exist so one lever can be tried alone on a RAM boot.  All UNTESTED live. */
extern int g_cfg_iframe_max_kb;   /* 0 = disabled (no SET_IFRAME_PARAM call)   */
extern int g_cfg_iframe_min_kb;   /* lower I-frame size bound, KB              */
extern int g_cfg_iframe_min_qp;
extern int g_cfg_iframe_max_qp;
extern int g_cfg_slices;          /* venc_enc_cfg.num_slices, 0 = driver default */
extern int g_cfg_idr_on_play;     /* 1 = request an IDR for a fresh/overrun client */
extern int g_cfg_codec_type;      /* venc_enc_cfg.codec_type_code (77 = Main)  */
/* Stage 6d TCP pacing: per-client unsent-byte cap (TIOCOUTQ).  0 = off. */
extern int g_cfg_tx_outq_cap;
extern int g_cfg_rtsp_auth;      /* immutable after startup; root Basic auth */

/* Global device file descriptors (defined in main.c) */
extern int g_isp_fd;
extern int g_subdev;
extern int g_vid_main;
extern int g_vid_sub;
extern int g_vid_td;
extern int g_venc_fd;
extern int g_chn0_fd;
extern int g_chn1_fd;

/* VENC DMA state */
extern void     *g_venc_virt;
extern uint32_t  g_venc_phys;
extern void     *g_venc_sub_virt;
extern uint32_t  g_venc_sub_phys;
extern int       g_sub_active;

/* VI capture buffer state */
extern void     *g_vi_bufs[VI_BUF_COUNT];
extern uint32_t  g_vi_buf_sizes[VI_BUF_COUNT];

#define VI_SUB_BUF_COUNT 2
extern void     *g_vi_sub_bufs[VI_SUB_BUF_COUNT];
extern uint32_t  g_vi_sub_buf_sizes[VI_SUB_BUF_COUNT];
extern uint32_t  g_vi_sub_mmap_offsets[VI_SUB_BUF_COUNT];

#define VI_TD_BUF_COUNT  2
extern void     *g_vi_td_bufs[VI_TD_BUF_COUNT];
extern uint32_t  g_vi_td_buf_sizes[VI_TD_BUF_COUNT];
