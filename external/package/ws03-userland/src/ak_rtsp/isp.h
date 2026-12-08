#pragma once
#include <stdint.h>

#include "night_engine.h"

int  isp_load_sensor_conf(void);
int  isp_pipeline_init(void);
int  isp_pipeline_init_night(void);
int  isp_reapply_awb_ex(void);
int  isp_tunnel(uint32_t inner_cmd, void *payload);
int  isp_3dnr_ref_setup(uint32_t width, uint32_t height);
int  isp_set_wb_manual(uint16_t r_gain, uint16_t g_gain, uint16_t b_gain);
int  isp_set_wb_auto(int is_night);
int  isp_set_flip_mirror(int flip, int mirror);
/* Re-send the last requested flip/mirror pair. Called once at boot and after
 * every day/night calibration subfile reload, because the reload restores the
 * file's own flipped readout. Default pair is (0, 0). */
int  isp_flip_mirror_reapply(void);
/* Resolved tuning-file path (/tmp override, per-sensor profile, bundled
 * generic, legacy); NULL if none. */
const char *isp_conf_path(void);
/* The same resolved path as a printable name ("none" when nothing exists). */
const char *isp_active_conf_path(void);

/* Frame rate. isp_set_frame_rate() sends the whole 24-byte frame-rate
 * attribute (high- and low-light halves identical, so ak_isp has no slower
 * low-light rate to fall back to) and the sensor rate. The tuning-file load
 * skips its frame-rate block; apply the policy together with AE after init
 * and on profile changes. */
int  isp_set_frame_rate(int fps, int vts);
/* ak_isp's view of the sensor rate (Ak_ISP_Get_Sensor_Fps), -1 on error. */
int  isp_get_sensor_fps(void);
/* After STREAMON: make the sensor rate a real write once more (fps-1, then
 * fps, each confirmed by isp_get_sensor_fps()). ak_isp only forwards a rate
 * that differs from the one it holds, and the sensor re-inits on STREAMON, so
 * this guarantees the requested rate reaches the sensor on every (re)start.
 * Returns 0 when ak_isp reports fps at the end. */
int  isp_reassert_sensor_fps(int fps, int vts);

int  isp_set_saturation(int value);
int  isp_set_contrast(int value);
int  isp_set_brightness(int value);
int  isp_set_sharpness(int value);
void isp_reset_picture_baselines(void);

/* Serialise GET-modify-SET on the 0x720-byte exposure attribute
 * (ISP_INNER_GET_EXPOSURE + ISP_INNER_SET_EXPOSURE).  Anyka's AE runs in the
 * kernel, but OUR writers do not: ae_set_tuning() (night thread) and
 * isp_set_brightness() (control thread) both read the whole struct, change a
 * few fields and write it back.  Interleaved, the second write would put the
 * first call's stale fields back - e.g. dropping a new exp_max.  Callers hold
 * the lock across the whole sequence; every buffer involved is local. */
void isp_expo_lock(void);
void isp_expo_unlock(void);

/* -------------------------------------------------------------------------
 * AWB colour statistics (stage 6d/7b Phase C).
 *
 * isp_awb_read() fills a hardware-independent sample for night_engine_step().
 * The 9376-byte driver block and the two 768-entry block-ratio arrays live in
 * FILE-SCOPE statics inside isp.c, never on a thread stack, and the struct it
 * returns points into them: one caller (the night thread) at a time. Reading
 * is a plain copy_to_user of a block the driver already keeps — it cannot
 * move the IR filter, touch a GPIO or turn the illuminator off.
 *
 * isp_get_awb_summary() is the self-contained variant for telemetry callers:
 * it reads and evaluates under one lock, so its result is consistent.
 * ------------------------------------------------------------------------- */
typedef struct {
    int      valid;                  /* 1 = statistics read and usable       */
    int      b9_rg_milli;            /* bin-9 R/G * 1000                     */
    int      b9_bg_milli;            /* bin-9 B/G * 1000                     */
    uint32_t b9_cnt;                 /* bin-9 sample count (frame size)      */
    int      non_ir_pct;             /* 0..100 of blocks off the IR fingerprint */
    int      b9_dist_milli;          /* bin-9 distance from the fingerprint  */
    int      blocks_valid;           /* blocks with g > 0                    */
} isp_awb_summary_t;

int  isp_awb_read(night_awb_stats_t *out);
int  isp_get_awb_summary(isp_awb_summary_t *out,
                         int ir_fp_rg_milli, int ir_fp_bg_milli,
                         int color_block_dist_milli);
