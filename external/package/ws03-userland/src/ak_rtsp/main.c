#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>

#include "ak_rtsp.h"
#include "rtsp_auth.h"
#include "ak_ioctls.h"
#include "isp.h"
#include "ircut.h"
#include "ae.h"
#include "night.h"
#include "control.h"
#include "vi.h"
#include "venc.h"
#include "audio.h"
#include "audio_dsp.h"
#include "rtsp.h"
#include "version.h"

static volatile sig_atomic_t g_grab_request = 0;
static volatile sig_atomic_t g_quit_request = 0;
static int                   g_grab_counter = 0;

static void sigusr1_handler(int sig) { (void)sig; g_grab_request = 1; }
static void sigterm_handler(int sig) { (void)sig; g_quit_request = 1; }

int g_mains_hz          = MAINS_DEFAULT_HZ;
int g_cfg_fps           = ENC_FPS;
int g_cfg_gop           = ENC_GOP;
int g_cfg_kbps          = 2048;
int g_cfg_sub_kbps      = 512;
int g_cfg_enable_sub    = 1;
int g_cfg_enable_audio  = 1;
int g_cfg_audio_peer_pb = 0;
/* VENC rate-control overrides (stage 9 / Batch 1 F1).  -1 means "keep the
 * built-in default", so the shipped behaviour is unchanged unless a flag is
 * given.  Anyka's ak_venc is closed, so these flags settled the RC on the
 * camera without a rebuild per candidate (2026-11-29, venc.c top comment):
 * initqp moves the IDR size, delta/minqp barely do, and a non-zero
 * rc.I_pic_size oopses the driver - --idrmax is therefore refused (forced 0). */
int g_cfg_initqp         = -1;
int g_cfg_idrmax         = -1;
int g_cfg_delta          = -1;
int g_cfg_minqp          = -1;
int g_cfg_rcmode         = -1;
int g_cfg_maxqp          = -1;
/* 1 = yield inside a large NAL (RTP-packet granularity) when the TCP socket
 * is full; 0 = the 2026-11-29 Batch-1 behaviour (budget checked between
 * NALs only), kept for A/B measurement. */
int g_cfg_tx_nal_yield   = 1;
/* Per-client TCP send queue (rtsp.c handle_client): SO_SNDBUF and
 * TCP_NOTSENT_LOWAT (0 = not set).  2026-11-29, 20-30 s dual pulls on the
 * camera: 64 KB + 16 KB averaged ~1.8 audio holes > 100 ms per run against
 * ~4.0 with 128 KB and no low-water mark, fps and bitrate unchanged.  A modest
 * gain (Wi-Fi stalls also hit the /sub connection), so both stay overridable. */
int g_cfg_sndbuf         = 65536;
int g_cfg_notsent_lowat  = 16384;

/* Stage 6c/6d (overhaul ov2) VENC hardware levers.  All five were exercised on
 * a RAM boot on 2026-11-30 (internal probe report, not published):
 *
 *   --idr-on-play 1   WORKS (ioctl 0x400456f3, rc=0 errno=0).  Join latency no
 *                     longer depends on GOP phase: 3,572/493 ms -> 68-140 ms.
 *                     ON by default from ov2; pass --idr-on-play 0 to disable.
 *   --iframe-max-kb   accepted (0x401056f9) but NOT a ceiling: mean IDR
 *                     273 -> 140 KB, max still 243 KB against a 120 KB cap, and
 *                     P frames collapse to 436 B.  Stays 0 (disabled).
 *   --slices          reaches a rc=0 CREATE_ENC but the driver ignores it
 *                     (/proc/venc/stat still numSlices 1).  Stays 0.
 *   --codec-type      only 77 (H264_PROFILE_IDC_MAIN) is safe: 0 returns
 *                     EFAULT (errno 14) at CREATE_ENC.  See ak_ioctls.h.
 *   --tx-outq-cap     no measurable difference at that test's ~1.7 Mb/s load;
 *                     see g_cfg_tx_outq_cap below for the high-motion result. */
int g_cfg_iframe_max_kb  = 0;     /* disabled: no SET_IFRAME_PARAM at all   */
int g_cfg_iframe_min_kb  = 40;
int g_cfg_iframe_min_qp  = 28;
int g_cfg_iframe_max_qp  = 48;
int g_cfg_slices         = 0;     /* 0 = driver default (1 slice per frame) */
int g_cfg_idr_on_play    = 1;     /* 1 = ask the encoder for an IDR on join  */
int g_cfg_codec_type     = H264_PROFILE_IDC_MAIN;  /* 77, only safe value  */
/* Stage 6d: TCP pacing by TIOCOUTQ.  A client whose kernel queue plus
 * userspace coalescer already holds this much yields to audio/RTCP instead
 * of pushing more video.  0 disables the check.
 *
 * Off by default since 2026-12-01: on Linux TCP, TIOCOUTQ counts sent but
 * unacknowledged bytes too, so any cap bounds data in flight per round trip.
 * At 28672 a high-motion main stream (8.3-9.7 Mb/s) fell behind by up to
 * 1.6 s, the 1.5 MiB fan-out ring evicted unsent frames and the viewer froze
 * until the next IDR (5 of 6 day runs lost frames; 20 fps delivered at
 * 9.7 Mb/s).  Without it: 0 of 4 runs lost frames, day 30 fps and night
 * 24 fps, audio at most 168 ms late at peak (27 ms at night).  Evidence:
 * internal day and night capture logs (not published). */
int g_cfg_tx_outq_cap    = 0;
int g_cfg_rtsp_auth      = 1;

int g_isp_fd   = -1;
int g_subdev   = -1;
int g_vid_main = -1;
int g_vid_sub  = -1;
int g_vid_td   = -1;
int g_venc_fd  = -1;
int g_chn0_fd  = -1;
int g_chn1_fd  = -1;

void     *g_venc_virt     = MAP_FAILED;
uint32_t  g_venc_phys     = 0;
void     *g_venc_sub_virt = MAP_FAILED;
uint32_t  g_venc_sub_phys = 0;
int       g_sub_active    = 0;

void     *g_vi_bufs[VI_BUF_COUNT];
uint32_t  g_vi_buf_sizes[VI_BUF_COUNT];

void     *g_vi_sub_bufs[VI_SUB_BUF_COUNT];
uint32_t  g_vi_sub_buf_sizes[VI_SUB_BUF_COUNT];
uint32_t  g_vi_sub_mmap_offsets[VI_SUB_BUF_COUNT];

void     *g_vi_td_bufs[VI_TD_BUF_COUNT];
uint32_t  g_vi_td_buf_sizes[VI_TD_BUF_COUNT];

/* Name the node. One perror for five opens hid which file was missing, and a
 * redirected stderr is block-buffered, so a later SIGSEGV used to swallow it. */
static int open_one(int *fd, const char *path, int flags)
{
    *fd = open(path, flags);
    if (*fd < 0) {
        fprintf(stderr, "[ak_rtsp] open %s: %s\n", path, strerror(errno));
        fflush(stderr);
        return -1;
    }
    return 0;
}

static int open_isp_vi_devices(void)
{
    int rc = 0;
    if (open_one(&g_isp_fd,   DEV_ISP,        O_RDWR) < 0) rc = -1;
    if (open_one(&g_subdev,   DEV_SUBDEV,     O_RDWR | O_NONBLOCK) < 0) rc = -1;
    if (open_one(&g_vid_main, DEV_VIDEO_MAIN, O_RDWR | O_NONBLOCK) < 0) rc = -1;
    if (open_one(&g_vid_sub,  DEV_VIDEO_SUB,  O_RDWR | O_NONBLOCK) < 0) rc = -1;
    if (open_one(&g_vid_td,   DEV_VIDEO_TD,   O_RDWR | O_NONBLOCK) < 0) rc = -1;
    if (rc < 0) return -1;
    printf("[ak_rtsp] ISP/VI devices opened\n");
    return 0;
}

static int open_venc_devices(void)
{
    g_venc_fd = open(DEV_VENC,      O_RDWR);
    g_chn0_fd = open(DEV_VENC_CHN0, O_RDWR | O_NONBLOCK);

    if (g_venc_fd < 0 || g_chn0_fd < 0) {
        perror("open_venc_devices");
        return -1;
    }
    printf("[ak_rtsp] VENC devices opened\n");
    return 0;
}

static void close_devices(void)
{
    int i;
    uint32_t chn0 = 0, chn1 = 1;

    if (g_chn1_fd >= 0) ioctl(g_chn1_fd, VENC_IOCTL_DEACTIVATE, &chn1);
    if (g_chn0_fd >= 0) ioctl(g_chn0_fd, VENC_IOCTL_DEACTIVATE, &chn0);

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (g_vid_main >= 0) ioctl(g_vid_main, VI_IOCTL_STREAMOFF, &type);
    if (g_vid_sub  >= 0) ioctl(g_vid_sub,  VI_IOCTL_STREAMOFF, &type);
    if (g_vid_td   >= 0) ioctl(g_vid_td,   VI_IOCTL_STREAMOFF, &type);

    for (i = 0; i < VI_BUF_COUNT; i++)
        if (g_vi_bufs[i] && g_vi_bufs[i] != MAP_FAILED)
            munmap(g_vi_bufs[i], g_vi_buf_sizes[i]);

    for (i = 0; i < VI_SUB_BUF_COUNT; i++)
        if (g_vi_sub_bufs[i] && g_vi_sub_bufs[i] != MAP_FAILED)
            munmap(g_vi_sub_bufs[i], g_vi_sub_buf_sizes[i]);

    for (i = 0; i < VI_TD_BUF_COUNT; i++)
        if (g_vi_td_bufs[i] && g_vi_td_bufs[i] != MAP_FAILED)
            munmap(g_vi_td_bufs[i], g_vi_td_buf_sizes[i]);

    audio_stop();

    if (g_venc_sub_virt != MAP_FAILED) munmap(g_venc_sub_virt, SUB_VENC_SIZE);
    if (g_venc_virt     != MAP_FAILED) munmap(g_venc_virt, ENC_VENC_SIZE);
    if (g_chn1_fd  >= 0) close(g_chn1_fd);
    if (g_chn0_fd  >= 0) close(g_chn0_fd);
    if (g_venc_fd  >= 0) close(g_venc_fd);
    if (g_vid_td   >= 0) close(g_vid_td);
    if (g_vid_sub  >= 0) close(g_vid_sub);
    if (g_vid_main >= 0) close(g_vid_main);
    if (g_subdev   >= 0) close(g_subdev);
    if (g_isp_fd   >= 0) close(g_isp_fd);
}

int g_sensor_line_rate = SENSOR_LINE_RATE_SC4336;
int g_sensor_in_w = ENC_WIDTH;
int g_sensor_in_h = ENC_HEIGHT;

/* Per-sensor tuning rows (ak_rtsp.h: SensorProfile). Both sensors run the same
 * GPL driver skeleton, but the timing differs and
 * each needs its own night/AE calibration, so nothing here is shared by
 * accident. Fields that are not yet calibrated independently carry the
 * SC4336-verified value; change one row, never both. */
const SensorProfile g_sensor_profile_sc4336 = {
    .name                  = "sc4336",
    .line_rate             = SENSOR_LINE_RATE_SC4336,
    .exp_margin            = SENSOR_EXP_MARGIN,
    .default_flip          = 0,
    .default_mirror        = 0,
    .isp_conf_path         = "/etc/sensor/isp_sc4336.conf",
    /* Lit room 2026-12-06: the DAY AE parks a_gain at 61-65 % of the ceiling,
     * so 55 tripped night; only read when night.total_gain_max is 0. */
    .night_exp_pct         = 90,
    /* `night learn` in a dark room under the IR lamps, 2026-12-06 (SC4336 unit). The
     * old 1.011/1.053 scored 79-83 % of those IR blocks as colour, which let
     * the dark room flap back to day. */
    .night_ir_fp_rg_milli  = 1087,
    .night_ir_fp_bg_milli  = 1026,
    /* Dark IR room: 0.050 -> 34 % non-IR, 0.100 -> 13 %, 0.120 -> 9-10 %.
     * A lit room under IR averages 0.176 from this fingerprint. */
    .night_colour_block_dist_milli = 120,
    .night_colour_day_pct  = 35,
    /* Notches/gate measured on the SC4336 module (audio_dsp.h). */
    .audio                 = &AUDIO_PROFILE_SC4336,
};

const SensorProfile g_sensor_profile_sc3336 = {
    .name                  = "sc3336",
    .line_rate             = SENSOR_LINE_RATE_SC3336,
    .exp_margin            = SENSOR_EXP_MARGIN,
    .default_flip          = 0,
    .default_mirror        = 0,
    .isp_conf_path         = "/etc/sensor/isp_sc3336.conf",
    /* Lit room 2026-12-06: the DAY AE parks a_gain at 55-59 % of the ceiling,
     * so 55 tripped night; only read when night.total_gain_max is 0. */
    .night_exp_pct         = 90,
    /* `night learn` in a dark room under the IR lamps, 2026-12-06 (SC3336 unit). The
     * old 1.011/1.053 scored 80-86 % of those IR blocks as colour. */
    .night_ir_fp_rg_milli  = 1098,
    .night_ir_fp_bg_milli  = 1008,
    /* Dark IR room: 0.050 -> 44 % non-IR, 0.100 -> 17 %, 0.120 -> 10-11 %.
     * A lit room under IR averages 0.231 from this fingerprint. */
    .night_colour_block_dist_milli = 120,
    .night_colour_day_pct  = 35,
    /* The ov13 chain the SC3336 unit shipped and was approved on. */
    .audio                 = &AUDIO_PROFILE_SC3336,
};

const SensorProfile *g_sensor_profile = &g_sensor_profile_sc4336;

static int sc4336_full_res(void)
{
    /* An older module (ov9) has no parameter and uses the sensor crop. */
    FILE *f = fopen("/sys/module/sensor_sc4336/parameters/full_res", "re");
    int mode = 0;
    if (!f) return 0;
    int parsed = fscanf(f, "%d", &mode);
    fclose(f);
    return parsed == 1 && mode != 0;
}

static int mains_config(const char *path)
{
    FILE *f = fopen(path, "re");
    if (!f) return MAINS_DEFAULT_HZ;

    char *line = NULL;
    size_t cap = 0;
    int hz = MAINS_DEFAULT_HZ;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) >= 0) {
        if (n && line[n - 1] == '\n') line[--n] = '\0';
        if (n && line[n - 1] == '\r') line[--n] = '\0';
        if (n >= 9 && !memcmp(line, "mains.hz=", 9))
            hz = n == 11 && !memcmp(line + 9, "50", 2) ? 50 : MAINS_DEFAULT_HZ;
    }
    if (ferror(f)) hz = MAINS_DEFAULT_HZ;
    free(line);
    fclose(f);
    return hz;
}

int main(int argc, char **argv)
{
    /* Line-buffer stderr so a failure line reaches the log even when fd 2 is
     * a file (S95ws03 redirects it). A block-buffered perror was lost when
     * the old error path SIGSEGV'd before exit flushed stdio. */
    setvbuf(stderr, NULL, _IOLBF, 0);

    /* dropbear runs at nice +10 (S50dropbear), so `S95ws03 restart` typed
     * over SSH, or the OTA driver's restore path, would hand every thread of
     * a hand-started streamer +10 and the audio and RTSP send threads would
     * lose to the web server. Start from nice 0, as a boot-time start does,
     * before any thread is created: each new thread inherits this value, and
     * the pump then sets its own (pump_sched.h). Root is needed only to go
     * below the inherited value; a failure leaves the old value, as before. */
    if (setpriority(PRIO_PROCESS, 0, 0) != 0)
        fprintf(stderr, "[ak_rtsp] nice 0 failed: %s (continuing)\n", strerror(errno));

    /* Both sensor modules bind the same DT node; anyka-board.sh loads one.
     * Two at once is a broken boot, not something to stream from. */
    const int sc3336 = access("/sys/module/sensor_sc3336", F_OK) == 0;
    if (sc3336 && access("/sys/module/sensor_sc4336", F_OK) == 0) {
        fprintf(stderr, "[ak_rtsp] more than one sensor module loaded\n");
        return 1;
    }
    /* Pick the tuning row BEFORE anything reads SENSOR_VTS() or a default.
     * Every per-sensor number (timing, ISP file, night defaults, readout
     * order) then comes from that row and nowhere else. */
    g_sensor_profile  = sc3336 ? &g_sensor_profile_sc3336 : &g_sensor_profile_sc4336;
    g_sensor_line_rate = g_sensor_profile->line_rate;
    int sensor_max_fps = SENSOR_CROP_MAX_FPS;
    if (g_sensor_profile == &g_sensor_profile_sc4336 && sc4336_full_res()) {
        g_sensor_in_w = SC4336_FULL_WIDTH;
        g_sensor_in_h = SC4336_FULL_HEIGHT;
        sensor_max_fps = SENSOR_FULL_MAX_FPS;
    }
    /* Publish the row's night defaults before control_start() (below) can
     * accept a SET: the profile row, not a literal in night.c, is the single
     * source for exp_pct / ir_fp_rg / ir_fp_bg. */
    night_apply_sensor_profile();
    /* Same row selects the audio DSP: notch set, gate level/floor and mic gain
     * start from this sensor's profile; logged once below. Before control_start()
     * so no SET can race the defaults. */
    audio_apply_profile(g_sensor_profile->audio);

    const char *grab_then_exit = NULL;
    const char *config_path = "/etc/ws03.conf";
    g_cfg_rtsp_auth = rtsp_auth_config(config_path);
    g_mains_hz = mains_config(config_path);
    int fps_explicit = 0;
    int gop_explicit = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--verbose-ae") == 0) {
            ae_set_log_enabled(1);
        } else if (strcmp(argv[i], "--no-sub") == 0) {
            g_cfg_enable_sub = 0;
        } else if (strcmp(argv[i], "--no-auth") == 0) {
            g_cfg_rtsp_auth = 0;
        } else if (strcmp(argv[i], "--no-audio") == 0) {
            g_cfg_enable_audio = 0;
        } else if (strcmp(argv[i], "--audio-peer-playback") == 0) {
            g_cfg_audio_peer_pb = 1;
        } else if (strcmp(argv[i], "--mains-hz") == 0) {
            if (++i == argc || (strcmp(argv[i], "50") && strcmp(argv[i], "60"))) {
                fprintf(stderr, "[ak_rtsp] --mains-hz requires 50 or 60\n");
                return 1;
            }
            g_mains_hz = atoi(argv[i]);
        } else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) {
            int f = atoi(argv[++i]);
            if (f < 10 || f > sensor_max_fps) {
                fprintf(stderr,
                        "[ak_rtsp] --fps %d out of range 10..%d, clamped\n",
                        f, sensor_max_fps);
                if (f < 10)
                    f = 10;
                else
                    f = sensor_max_fps;
            }
            g_cfg_fps = f;
            fps_explicit = 1;
        } else if (strcmp(argv[i], "--gop") == 0 && i + 1 < argc) {
            int g = atoi(argv[++i]);
            if (g >= 5 && g <= 300) {
                g_cfg_gop = g;
                gop_explicit = 1;
            }
        } else if (strcmp(argv[i], "--kbps") == 0 && i + 1 < argc) {
            int k = atoi(argv[++i]);
            if (k >= 256 && k <= 6144) g_cfg_kbps = k;
        } else if (strcmp(argv[i], "--sub-kbps") == 0 && i + 1 < argc) {
            int k = atoi(argv[++i]);
            if (k >= 128 && k <= 2048) g_cfg_sub_kbps = k;
        } else if (strcmp(argv[i], "--audio-codec") == 0 && i + 1 < argc) {
            audio_codec_t c;
            if (audio_parse_codec(argv[++i], &c) == 0) audio_set_codec(c);
        } else if (strcmp(argv[i], "--initqp") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v >= 1 && v <= 62) g_cfg_initqp = v;
            else fprintf(stderr, "[ak_rtsp] --initqp %d out of range 1..62, ignored\n", v);
        } else if (strcmp(argv[i], "--idrmax") == 0 && i + 1 < argc) {
            /* Kept for the record only: venc.c refuses any non-zero value. */
            int v = atoi(argv[++i]);
            if (v >= 0) g_cfg_idrmax = v;
        } else if (strcmp(argv[i], "--delta") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v >= -12 && v <= 12) g_cfg_delta = v;
            else fprintf(stderr, "[ak_rtsp] --delta %d out of range -12..12, ignored\n", v);
        } else if (strcmp(argv[i], "--minqp") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v >= 10 && v <= 51) g_cfg_minqp = v;
        } else if (strcmp(argv[i], "--maxqp") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v >= 10 && v <= 51) g_cfg_maxqp = v;
        } else if (strcmp(argv[i], "--tx-nal-yield") == 0 && i + 1 < argc) {
            g_cfg_tx_nal_yield = atoi(argv[++i]) ? 1 : 0;
        } else if (strcmp(argv[i], "--sndbuf") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v >= 8192 && v <= 1048576) g_cfg_sndbuf = v;
        } else if (strcmp(argv[i], "--notsent-lowat") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v >= 0 && v <= 1048576) g_cfg_notsent_lowat = v;
        } else if (strcmp(argv[i], "--rcmode") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v >= 0 && v <= 5) g_cfg_rcmode = v;
        } else if (strcmp(argv[i], "--iframe-max-kb") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v >= 0 && v <= 1024) g_cfg_iframe_max_kb = v;
            else fprintf(stderr, "[ak_rtsp] --iframe-max-kb %d out of range 0..1024, ignored\n", v);
        } else if (strcmp(argv[i], "--iframe-min-kb") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v >= 1 && v <= 1024) g_cfg_iframe_min_kb = v;
            else fprintf(stderr, "[ak_rtsp] --iframe-min-kb %d out of range 1..1024, ignored\n", v);
        } else if (strcmp(argv[i], "--iframe-min-qp") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v >= 10 && v <= 51) g_cfg_iframe_min_qp = v;
            else fprintf(stderr, "[ak_rtsp] --iframe-min-qp %d out of range 10..51, ignored\n", v);
        } else if (strcmp(argv[i], "--iframe-max-qp") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v >= 10 && v <= 51) g_cfg_iframe_max_qp = v;
            else fprintf(stderr, "[ak_rtsp] --iframe-max-qp %d out of range 10..51, ignored\n", v);
        } else if (strcmp(argv[i], "--slices") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v >= 0 && v <= 81) g_cfg_slices = v;
            else fprintf(stderr, "[ak_rtsp] --slices %d out of range 0..81, ignored\n", v);
        } else if (strcmp(argv[i], "--idr-on-play") == 0 && i + 1 < argc) {
            g_cfg_idr_on_play = atoi(argv[++i]) ? 1 : 0;
        } else if (strcmp(argv[i], "--codec-type") == 0 && i + 1 < argc) {
            /* 0 is what ak_venc_open_ex passes (see the WARNING above the
             * H264_PROFILE_IDC_* table in ak_ioctls.h); anything up to
             * Constrained High is accepted so a live probe can try both. */
            int v = atoi(argv[++i]);
            if (v >= 0 && v <= 0x2ff) g_cfg_codec_type = v;
            else fprintf(stderr, "[ak_rtsp] --codec-type %d out of range 0..767, ignored\n", v);
        } else if (strcmp(argv[i], "--tx-outq-cap") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v >= 0 && v <= 1048576) g_cfg_tx_outq_cap = v;
            else fprintf(stderr, "[ak_rtsp] --tx-outq-cap %d out of range 0..1048576, ignored\n", v);
        } else if (strcmp(argv[i], "--grab-then-exit") == 0 && i + 1 < argc) {
            grab_then_exit = argv[++i];
        }
    }
    if (!fps_explicit) g_cfg_fps = mains_startup_fps(g_mains_hz, sensor_max_fps);
    if (!gop_explicit) g_cfg_gop = 2 * g_cfg_fps;
    fprintf(stderr, "[ak_rtsp] sensor %s: %dx%d, %d lines/s, max %d fps; "
            "mains %d Hz, %d/%d fps day/night, VTS %d, GOP %d\n",
            g_sensor_profile->name, g_sensor_in_w, g_sensor_in_h,
            g_sensor_line_rate, sensor_max_fps, g_mains_hz, g_cfg_fps,
            video_fps_for_mode(g_cfg_fps, 1), SENSOR_VTS(g_cfg_fps), g_cfg_gop);

    if (control_start() < 0) {
        fprintf(stderr, "[ak_rtsp] control_start failed, exiting\n");
        return 1;
    }
    print_build_info();
    signal(SIGUSR1, sigusr1_handler);
    signal(SIGINT,  sigterm_handler);
    signal(SIGTERM, sigterm_handler);
    signal(SIGPIPE, SIG_IGN);

    venc_reset_stale_channel();

    if (open_isp_vi_devices()  < 0) goto err;
    /* Per-sensor readout order. The profile pair is remembered by isp.c and
     * re-sent after every calibration reload (including the one below), so a
     * non-zero row value survives profile loads and day/night switches.
     * Failure is only a warning: the picture is rotated, not broken. */
    if (g_sensor_profile->default_flip || g_sensor_profile->default_mirror) {
        if (isp_set_flip_mirror(g_sensor_profile->default_flip,
                                g_sensor_profile->default_mirror) < 0)
            fprintf(stderr, "[ak_rtsp] sensor profile flip/mirror apply failed, continuing\n");
    }
    if (isp_load_sensor_conf() < 0) goto err;
    /* Must run before isp_pipeline_init(): the 3D-NR block and the ISP pipeline
     * allocate the reference buffers this request sizes. Failure is not fatal. */
    const struct vi_isp_window isp_win = vi_isp_window();
    if (isp_3dnr_ref_setup(isp_win.width, isp_win.height) < 0)
        fprintf(stderr, "[ak_rtsp] 3D-NR ref setup failed, continuing without it\n");
    if (isp_pipeline_init()    < 0) goto err;
    /* The profile just loaded carries its own readout order (isp_sc2331x:
     * 0x3221 = 0x66, i.e. 180 degrees). Re-send the requested pair so the
     * picture starts upright; failure is only a warning. */
    if (isp_flip_mirror_reapply() < 0)
        fprintf(stderr, "[ak_rtsp] flip/mirror apply failed, continuing\n");
    if (ae_init_isp_params()   < 0) goto err;

    ircut_init();
    if (vi_set_channel_attr()  < 0) goto err;
    if (vi_start_capture()     < 0) goto err;
    /* STREAMON re-initialised the sensor; a restart in the same boot finds
     * ak_isp already holding the requested rate and it would not forward an
     * identical request. Make the rate a real write once more. */
    {
        int f = g_cfg_fps;
        if (isp_reassert_sensor_fps(f, SENSOR_VTS(f)) < 0)
            fprintf(stderr, "[ak_rtsp] sensor fps %d not confirmed by ak_isp\n", f);
    }
    if (ae_start()             < 0) goto err;

    if (open_venc_devices()    < 0) goto err;
    if (ioctl(g_chn0_fd, 0x406056c7, 1) < 0)
        perror("VENC_IOCTL_SET_CHN_STATE ch0 (non-fatal)");

    if (venc_create_pool()     < 0) goto err;
    if (venc_create_encoder()  < 0) goto err;
    if (venc_bind_vi()         < 0) goto err;
    if (venc_activate()        < 0) goto err;

    if (venc_init_sub_channel() < 0)
        printf("[ak_rtsp] continuing with main stream only\n");

    night_start();

    if (audio_start() < 0)
        printf("[ak_rtsp] audio: init failed, continuing video-only\n");

    if (grab_then_exit) {
        /* 2 s is many frames at 30 fps. A sensor that never delivers
         * (sequence stuck, DQBUF/poll idle) must not exit 0 with a zero file. */
        int gr = vi_grab_sub_frame_wait(grab_then_exit, 2000);
        night_stop();
        ircut_shutdown();
        ae_stop();
        control_stop();
        close_devices();
        return gr == 0 ? 0 : 1;
    }

    if (rtsp_pump_start() < 0) goto err;

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) { perror("socket"); goto err_pump; }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family      = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port        = htons(RTSP_SERVER_PORT);

    if (bind(server_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0 ||
        listen(server_fd, 5) < 0) {
        perror("bind/listen");
        close(server_fd);
        goto err_pump;
    }

    printf("[ak_rtsp] Listening on port %d (main=/ sub=%s)...\n",
           RTSP_SERVER_PORT, g_sub_active ? "/sub" : "disabled");

    while (!g_quit_request) {
        if (g_grab_request) {
            g_grab_request = 0;
            char path[64];
            snprintf(path, sizeof(path), "/tmp/grab_%04d.yuv", ++g_grab_counter);
            vi_grab_sub_frame(path);
        }

        struct pollfd pfd = { .fd = server_fd, .events = POLLIN };
        int p = poll(&pfd, 1, 200);
        if (p < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        if (p == 0) continue;

        struct sockaddr_storage client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &addr_len);
        if (client_fd < 0) continue;
        spawn_client_thread(client_fd, &client_addr, addr_len);
    }

    close(server_fd);
    rtsp_pump_stop();
    night_stop();
    ircut_shutdown();
    ae_stop();
    control_stop();
    close_devices();
    return 0;

err_pump:
    rtsp_pump_stop();
err:
    fprintf(stderr, "[ak_rtsp] startup failed, exiting\n");
    fflush(stderr);
    night_stop();
    ircut_shutdown();
    ae_stop();
    control_stop();
    close_devices();
    return 1;
}
