#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>
#include <time.h>

#include "ak_rtsp.h"
#include "ak_ioctls.h"
#include "venc.h"

/* Rate-control defaults for VBR+.
 *
 * MEASURED 2026-11-29 on the camera (ak_venc_adapter V2.0.16, numSlices 1,
 * 2304x1296 @ 30 fps, GOP 60, 2048 kbps, static indoor scene; 25 candidates,
 * 20-30 s dual-stream pulls - internal report
 * REPORT_OV1_FINAL.md, not published):
 *  - initqp is the only CREATE_ENC knob that moves the IDR size: 99 (shipped)
 *    ~295 KB, 36 ~194 KB - but 36 also crushes P-frames to ~100 B.
 *  - delta 4..12, minqp 30..34, maxqp 38 leave the IDR at ~280-300 KB.
 *  - CBR (now with the correct qp_or_kbps = kbps) ~229 KB IDR, ~170 B P.
 *  - rc.I_pic_size != 0 (128000 and 1024 tried) is a KERNEL OOPS in
 *    dma_pool_alloc_obj+0x48c [ak_venc_adapter] inside CREATE_ENC; the
 *    calling thread dies and the VENC stays EBUSY until a power cycle.
 * No safe setting reaches the audit's 100-150 KB IDR with healthy P-frames,
 * so the shipped values stay; the switches stay for experiments, except that
 * a non-zero I_pic_size is refused (venc_rc_idrmax()).  */
#define VENC_RC_INITQP_DEFAULT    99      /* shipped: outside the documented 10..51 */
#define VENC_RC_IPIC_DEFAULT      0u      /* shipped: no I-frame cap at all         */
#define VENC_RC_IPIC_SUB_DEFAULT  0u
#define VENC_RC_DELTA_DEFAULT     0       /* shipped: no I-vs-P QP offset           */

static void reset_one_channel(const char *dev, uint32_t chn_id)
{
    int fd = open(dev, O_RDWR | O_NONBLOCK);
    if (fd < 0) return;
    int ret = ioctl(fd, VENC_IOCTL_DEACTIVATE, &chn_id);
    printf("[ak_rtsp] venc_reset_stale(%s ch%u): ret=%d errno=%d\n", dev, chn_id, ret, errno);
    close(fd);
}

void venc_reset_stale_channel(void)
{
    reset_one_channel(DEV_VENC_CHN0, 0);
    reset_one_channel(DEV_VENC_CHN1, 1);
}

static uint32_t venc_query_ring_pool_size_wh(uint16_t w, uint16_t h, uint32_t fallback)
{
    uint32_t buf[21];
    memset(buf, 0, sizeof(buf));

    buf[0] = H264_PROFILE_IDC_MAIN;
    buf[1] = 1;
    ((uint16_t *)buf)[4] = w;
    ((uint16_t *)buf)[5] = h;
    ((uint16_t *)buf)[6] = 60;
    ((uint16_t *)buf)[7] = 0;
    ((uint8_t  *)buf)[28] = 1;
    ((uint8_t  *)buf)[29] = 1;
    ((uint8_t  *)buf)[32] = 40;

    if (ioctl(g_venc_fd, VENC_IOCTL_QUERY_DMA, buf) < 0) {
        perror("VENC_IOCTL_QUERY_DMA");
        return fallback;
    }

    uint32_t count = buf[0];
    if (count == 0 || count > 20) return fallback;

    uint32_t pool_size = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t sz      = buf[1 + i];
        uint32_t aligned = (sz + 31u) & ~31u;
        pool_size += aligned;
    }
    printf("[ak_rtsp] QUERY_DMA(%ux%u): %u blocks, ring=%u bytes\n", w, h, count, pool_size);
    return pool_size;
}

int venc_create_pool(void)
{
    uint32_t ring_size = venc_query_ring_pool_size_wh(ENC_WIDTH, ENC_HEIGHT, ENC_RING_SIZE);
    struct venc_dma_pool_desc pool;

    memset(&pool, 0, sizeof(pool));
    pool.create      = 1;
    pool.is_external = 0;
    pool.pool_size   = ring_size;
    if (ioctl(g_chn0_fd, VENC_IOCTL_CREATE_POOL, &pool) < 0) {
        perror("VENC_IOCTL_CREATE_POOL ring ch0");
        return -1;
    }

    memset(&pool, 0, sizeof(pool));
    pool.create      = 1;
    pool.is_external = 1;
    pool.pool_size   = ENC_VENC_SIZE;
    if (ioctl(g_chn0_fd, VENC_IOCTL_CREATE_POOL, &pool) < 0) {
        perror("VENC_IOCTL_CREATE_POOL ext ch0");
        return -1;
    }

    g_venc_phys = pool.phys_base;
    g_venc_virt = mmap(NULL, ENC_VENC_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g_chn0_fd, 0);
    if (g_venc_virt == MAP_FAILED) {
        perror("mmap venc ch0");
        return -1;
    }
    printf("[ak_rtsp] venc ch0 DMA virt=%p kv_base=0x%08x phys=0x%08x\n",
           g_venc_virt, g_venc_phys, pool.phys_base2);
    return 0;
}

/* CREATE_ENC with the package-module number (100-byte struct) first; on ENOTTY retry the vendor-module number
 * (the kernel copies only the first 96 bytes there, so the same buffer works). Prints which one was used. */
static int venc_create_enc_ioctl(int fd, struct venc_create_enc_req *req)
{
    int r2 = -1, e2 = 0;
    if (ioctl(fd, VENC_IOCTL_CREATE_ENC_V2, req) == 0) {
        printf("[ak_rtsp] CREATE_ENC chn%d: used 0x%08x (100-byte struct, package modules) "
               "rc=%d initqp=%u I_pic_size=%u delta=%d minqp=%d maxqp=%u rc_mode=%u "
               "qp_or_kbps=%u qp2=%u\n",
               req->chn_id, (unsigned)VENC_IOCTL_CREATE_ENC_V2, 0,
               req->enc.initqp_vbrp, req->rc.I_pic_size, req->rc.delta,
               req->rc.minqp, req->rc.maxqp, req->enc.rc_mode,
               req->enc.qp_or_kbps, req->enc.qp2);
        return 0;
    }
    e2 = errno;
    if (errno != ENOTTY) {
        printf("[ak_rtsp] CREATE_ENC chn%d: 0x%08x rc=%d errno=%d\n",
               req->chn_id, (unsigned)VENC_IOCTL_CREATE_ENC_V2, r2, e2);
        return -1;
    }
    if (ioctl(fd, VENC_IOCTL_CREATE_ENC, req) == 0) {
        printf("[ak_rtsp] CREATE_ENC chn%d: used 0x%08x (96-byte struct, vendor modules; "
               "0x%08x gave ENOTTY) rc=%d initqp=%u I_pic_size=%u delta=%d minqp=%d maxqp=%u "
               "rc_mode=%u qp_or_kbps=%u qp2=%u\n",
               req->chn_id, (unsigned)VENC_IOCTL_CREATE_ENC, (unsigned)VENC_IOCTL_CREATE_ENC_V2, 0,
               req->enc.initqp_vbrp, req->rc.I_pic_size, req->rc.delta,
               req->rc.minqp, req->rc.maxqp, req->enc.rc_mode,
               req->enc.qp_or_kbps, req->enc.qp2);
        return 0;
    }
    printf("[ak_rtsp] CREATE_ENC chn%d: 0x%08x rc=%d errno=%d (after ENOTTY on V2)\n",
           req->chn_id, (unsigned)VENC_IOCTL_CREATE_ENC, -1, errno);
    return -1;
}

/* Rate-control accessors.  The defaults above are the shipped values, kept
 * after the 2026-11-29 measurement (see the comment at the top):
 *  - initqp_vbrp 99 is outside the header's documented 10..51 range, and the
 *    driver then picks the QP itself (IDR ~295 KB, P ~1 KB on a static scene);
 *    a real QP such as 36 shrinks the IDR but starves the P-frames.
 *  - rc.I_pic_size must stay 0 (non-zero oopses the driver).
 * --initqp/--delta/--minqp/--maxqp/--rcmode stay overridable for experiments. */
static int venc_rc_initqp(void) { return g_cfg_initqp >= 0 ? g_cfg_initqp : VENC_RC_INITQP_DEFAULT; }
static int venc_rc_delta(void)  { return g_cfg_delta  >= 0 ? g_cfg_delta  : VENC_RC_DELTA_DEFAULT; }
static int venc_rc_minqp(void)  { return g_cfg_minqp  >= 0 ? g_cfg_minqp  : 28; }
static uint32_t venc_rc_rcmode(void) { return g_cfg_rcmode >= 0 ? (uint32_t)g_cfg_rcmode : VENC_RC_VBRP; }
static uint32_t venc_rc_idrmax(int chn)
{
    if (g_cfg_idrmax > 0) {
        /* Seen twice on 2026-11-29: any non-zero rc.I_pic_size oopses
         * ak_venc_adapter V2.0.16 in CREATE_ENC and wedges the VENC until a
         * power cycle.  Never pass it to the driver. */
        printf("[ak_rtsp] --idrmax %d refused: a non-zero I_pic_size oopses "
               "ak_venc_adapter (dma_pool_alloc_obj); using 0\n", g_cfg_idrmax);
        g_cfg_idrmax = 0;
    }
    return chn == 0 ? VENC_RC_IPIC_DEFAULT : VENC_RC_IPIC_SUB_DEFAULT;
}
static int venc_rc_maxqp(void) { return g_cfg_maxqp >= 0 ? g_cfg_maxqp : 43; }

/* +0x24/+0x26 change meaning with rc_mode (ak_ioctls.h, struct venc_enc_cfg):
 *   VBR+ : qp_or_kbps = minqp,    qp2 = maxqp
 *   CBR  : qp_or_kbps = max_kbps, qp2 = initqp
 *   AVBR : qp_or_kbps = initqp
 * Before 2026-11-29 both fields were always minqp/43, so a CBR request
 * (--rcmode 2) asked the encoder for 28 kbps. */
static void venc_rc_fill_mode(struct venc_enc_cfg *e, uint32_t kbps)
{
    int iq = venc_rc_initqp();
    if (iq < 10 || iq > 51) iq = 36;      /* CBR/AVBR initqp must be a real QP */
    switch (e->rc_mode) {
    case VENC_RC_CBR:
        e->qp_or_kbps = (uint16_t)kbps;
        e->qp2        = (uint16_t)iq;
        break;
    case VENC_RC_AVBR:
        e->qp_or_kbps = (uint16_t)iq;
        e->qp2        = 0;
        break;
    default:
        e->qp_or_kbps = (uint16_t)venc_rc_minqp();
        e->qp2        = (uint16_t)venc_rc_maxqp();
        break;
    }
}

/* -------------------------------------------------------------------------
 * Stage 6c hardware levers (all UNTESTED live; each is off by default)
 * ------------------------------------------------------------------------- */

/* I-frame size / QP cap, VENC_IOCTL_SET_IFRAME_PARAM (0x401056f9).  Sent right
 * after CREATE_ENC succeeds, and only when --iframe-max-kb > 0: the shipped
 * encoder is left completely untouched otherwise.  Failure is logged, never
 * fatal - the encoder is already running at that point. */
static int venc_apply_iframe_param(int fd, uint32_t chn)
{
    if (g_cfg_iframe_max_kb <= 0) {
        printf("[ak_rtsp] SET_IFRAME_PARAM ch%u: disabled (--iframe-max-kb 0)\n", chn);
        return 0;
    }

    struct venc_iframe_param_req ip;
    memset(&ip, 0, sizeof(ip));
    ip.chn_id  = chn;
    ip.min_iqp = (uint16_t)g_cfg_iframe_min_qp;
    ip.max_iqp = (uint16_t)g_cfg_iframe_max_qp;
    ip.min_kb  = (uint32_t)(g_cfg_iframe_min_kb > 0 ? g_cfg_iframe_min_kb : 0);
    ip.max_kb  = (uint32_t)g_cfg_iframe_max_kb;
    /* The driver's parameter check refuses min > max, so make the two pairs
     * consistent rather than failing the ioctl outright. */
    if (ip.min_kb > ip.max_kb) ip.min_kb = ip.max_kb;
    if (ip.max_iqp < ip.min_iqp) ip.max_iqp = ip.min_iqp;

    errno = 0;
    int rc = ioctl(fd, VENC_IOCTL_SET_IFRAME_PARAM, &ip);
    printf("[ak_rtsp] SET_IFRAME_PARAM ch%u (0x%08x): rc=%d errno=%d "
           "min_iqp=%u max_iqp=%u min_kb=%u max_kb=%u\n",
           chn, (unsigned)VENC_IOCTL_SET_IFRAME_PARAM, rc, errno,
           ip.min_iqp, ip.max_iqp, ip.min_kb, ip.max_kb);
    return rc;
}

/* On-demand IDR, VENC_IOCTL_SET_ENC_IFRAME (0x400456f3).  Called from client
 * threads when a viewer has no fresh IDR in the fan-out ring (join or overrun).
 * One request per 250 ms per channel: four viewers joining together, or one
 * client overrunning repeatedly, must not turn into an IDR storm that eats the
 * whole bitrate budget. */
#define VENC_IDR_MIN_INTERVAL_MS 250

static pthread_mutex_t g_idr_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t        g_idr_last_ms[2];
static unsigned long   g_idr_suppressed[2];

static uint64_t venc_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

int venc_request_idr(int chn)
{
    if (chn < 0 || chn > 1) return -1;
    int fd = (chn == 0) ? g_chn0_fd : g_chn1_fd;
    if (fd < 0) return -1;

    uint64_t now = venc_now_ms();
    pthread_mutex_lock(&g_idr_lock);
    if (g_idr_last_ms[chn] != 0 && now - g_idr_last_ms[chn] < VENC_IDR_MIN_INTERVAL_MS) {
        g_idr_suppressed[chn]++;
        unsigned long n = g_idr_suppressed[chn];
        pthread_mutex_unlock(&g_idr_lock);
        /* Quiet by design: say it once, then only every 100th. */
        if (n == 1 || n % 100 == 0)
            printf("[ak_rtsp] SET_ENC_IFRAME ch%d suppressed (%luth within %d ms)\n",
                   chn, n, VENC_IDR_MIN_INTERVAL_MS);
        return 0;
    }
    g_idr_last_ms[chn] = now;
    pthread_mutex_unlock(&g_idr_lock);

    uint32_t chn_id = (uint32_t)chn;
    errno = 0;
    int rc = ioctl(fd, VENC_IOCTL_SET_ENC_IFRAME, &chn_id);
    printf("[ak_rtsp] SET_ENC_IFRAME ch%u (0x%08x): rc=%d errno=%d\n",
           chn_id, (unsigned)VENC_IOCTL_SET_ENC_IFRAME, rc, errno);
    return rc < 0 ? -1 : 0;
}

int venc_create_encoder(void)
{
    struct venc_create_enc_req req;
    memset(&req, 0, sizeof(req));

    req.chn_id               = 0;
    /* --codec-type: ak_venc_open_ex passes 0 here and lets the encoder use the
     * H264 config cached by VENC_IOCTL_QUERY_DMA (ak_ioctls.h:178).  Default
     * stays 77 (Main) so the shipped stream is unchanged; 0 is the isolated
     * live probe. */
    req.enc.codec_type_code  = (uint32_t)g_cfg_codec_type;
    req.enc.chroma_mode      = 1;
    req.enc.width            = ENC_WIDTH;
    req.enc.height           = ENC_HEIGHT;
    req.enc.rc_mode          = (uint32_t)venc_rc_rcmode();
    req.enc.fps              = (uint16_t)g_cfg_fps;
    req.enc.goplen           = (uint16_t)g_cfg_gop;
    /* 0 here used to leave the driver's ceiling unset. Match the rate we
     * asked the sensor for, on both channels (R2). */
    req.enc.max_fps          = req.enc.fps;
    req.enc.enc_level        = 50;  /* WS03 fix: H.264 Level 5.0 for 2304x1296 (stock 4D0032) */
    req.enc.max_kbps_vbrp    = (uint16_t)(g_cfg_kbps > 0 ? g_cfg_kbps : 2048);
    req.enc.initqp_vbrp      = (uint16_t)venc_rc_initqp();
    /* Hardware multi-slice (venc_enc_cfg +0x2c).  0 = driver default (1). */
    req.enc.num_slices       = (uint16_t)(g_cfg_slices > 0 ? g_cfg_slices : 0);
    venc_rc_fill_mode(&req.enc, req.enc.max_kbps_vbrp);
    req.smart.smart_mode     = 0;
    req.smart.smart_goplen   = 100;
    req.smart.smart_quality  = 50;
    req.rc_flag              = 1;
    req.rc.cub_size          = 0;
    req.rc.minqp             = (int16_t)venc_rc_minqp();
    req.rc.maxqp             = (uint16_t)venc_rc_maxqp();
    req.rc.delta             = (int32_t)venc_rc_delta();
    req.rc.I_pic_size        = venc_rc_idrmax(0);
    req.rc.srd_threshold     = 128;
    req.rc.flag              = 1;
    req.rc.flag2             = 40;

    printf("[ak_rtsp] ch0 CREATE_ENC (%ux%u @%ufps max_fps=%u gop=%u kbps=%u L5.0 "
           "initqp=%d I_pic_size=%u delta=%d minqp=%d codec_type=%u slices=%u) ...\n",
           req.enc.width, req.enc.height, req.enc.fps, req.enc.max_fps,
           req.enc.goplen, req.enc.max_kbps_vbrp,
           req.enc.initqp_vbrp, req.rc.I_pic_size, req.rc.delta, req.rc.minqp,
           req.enc.codec_type_code, req.enc.num_slices);
    if (venc_create_enc_ioctl(g_chn0_fd, &req) < 0) {
        perror("VENC_IOCTL_CREATE_ENC ch0");
        return -1;
    }
    /* Only now can the channel accept a runtime I-frame cap. */
    (void)venc_apply_iframe_param(g_chn0_fd, 0);
    return 0;
}

int venc_bind_vi(void)
{
    struct venc_bind_vi_req bind;
    memset(&bind, 0, sizeof(bind));
    bind.venc_chn_id   = 0;
    bind.vi_chn_packed = 0;
    bind.param0        = ENC_WIDTH;
    bind.param1        = ENC_HEIGHT;
    bind.encode_mode   = 1;

    if (ioctl(g_chn0_fd, VENC_IOCTL_BIND_VI_CHN, &bind) < 0) {
        perror("VENC_IOCTL_BIND_VI_CHN ch0");
        return -1;
    }
    return 0;
}

int venc_activate(void)
{
    uint32_t chn_id = 0;
    if (ioctl(g_chn0_fd, VENC_IOCTL_ACTIVATE, &chn_id) < 0) {
        perror("VENC_IOCTL_ACTIVATE ch0");
        return -1;
    }
    printf("[ak_rtsp] ch0 ACTIVATE OK\n");
    return 0;
}

int venc_init_sub_channel(void)
{
    if (!g_cfg_enable_sub) {
        printf("[ak_rtsp] sub-stream disabled via config\n");
        return 0;
    }
    g_chn1_fd = open(DEV_VENC_CHN1, O_RDWR | O_NONBLOCK);
    if (g_chn1_fd < 0) {
        perror("open /dev/venc-chn1 (sub-stream unavailable)");
        return -1;
    }

    if (ioctl(g_chn1_fd, 0x406056c7, 1) < 0)
        perror("SET_CHN_STATE ch1 (non-fatal)");

    uint32_t ring_size = venc_query_ring_pool_size_wh(SUB_ENC_WIDTH, SUB_ENC_HEIGHT, SUB_RING_SIZE);
    struct venc_dma_pool_desc pool;
    memset(&pool, 0, sizeof(pool));
    pool.create      = 1;
    pool.is_external = 0;
    pool.pool_size   = ring_size;
    if (ioctl(g_chn1_fd, VENC_IOCTL_CREATE_POOL, &pool) < 0) {
        perror("CREATE_POOL ring ch1");
        goto fail;
    }

    memset(&pool, 0, sizeof(pool));
    pool.create      = 1;
    pool.is_external = 1;
    pool.pool_size   = SUB_VENC_SIZE;
    if (ioctl(g_chn1_fd, VENC_IOCTL_CREATE_POOL, &pool) < 0) {
        perror("CREATE_POOL ext ch1");
        goto fail;
    }

    g_venc_sub_phys = pool.phys_base;
    g_venc_sub_virt = mmap(NULL, SUB_VENC_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g_chn1_fd, 0);
    if (g_venc_sub_virt == MAP_FAILED) {
        perror("mmap venc ch1");
        goto fail;
    }

    struct venc_create_enc_req req;
    memset(&req, 0, sizeof(req));
    req.chn_id               = 1;
    req.enc.codec_type_code  = H264_PROFILE_IDC_MAIN;
    req.enc.chroma_mode      = 1;
    req.enc.width            = SUB_ENC_WIDTH;
    req.enc.height           = SUB_ENC_HEIGHT;
    req.enc.rc_mode          = (uint32_t)venc_rc_rcmode();
    req.enc.fps              = (uint16_t)g_cfg_fps;
    req.enc.goplen           = (uint16_t)g_cfg_gop;
    req.enc.max_fps          = req.enc.fps;
    req.enc.enc_level        = 31;  /* Level 3.1 for 640x360 */
    req.enc.max_kbps_vbrp    = (uint16_t)(g_cfg_sub_kbps > 0 ? g_cfg_sub_kbps : 512);
    req.enc.initqp_vbrp      = (uint16_t)venc_rc_initqp();
    venc_rc_fill_mode(&req.enc, req.enc.max_kbps_vbrp);
    req.smart.smart_mode     = 0;
    req.smart.smart_goplen   = 100;
    req.smart.smart_quality  = 50;
    req.rc_flag              = 1;
    req.rc.minqp             = (int16_t)venc_rc_minqp();
    req.rc.maxqp             = (uint16_t)venc_rc_maxqp();
    req.rc.delta             = (int32_t)venc_rc_delta();
    req.rc.I_pic_size        = venc_rc_idrmax(1);
    req.rc.srd_threshold     = 128;
    req.rc.flag              = 1;
    req.rc.flag2             = 40;

    if (venc_create_enc_ioctl(g_chn1_fd, &req) < 0) {
        perror("CREATE_ENC ch1");
        goto fail_unmap;
    }

    struct venc_bind_vi_req bind;
    memset(&bind, 0, sizeof(bind));
    bind.venc_chn_id   = 1;
    bind.vi_chn_packed = 1; /* dev 0, vi_chn 1 = sub */
    bind.param0        = SUB_ENC_WIDTH;
    bind.param1        = SUB_ENC_HEIGHT;
    bind.encode_mode   = 1;
    if (ioctl(g_chn1_fd, VENC_IOCTL_BIND_VI_CHN, &bind) < 0) {
        perror("BIND_VI_CHN ch1");
        goto fail_unmap;
    }

    uint32_t chn_id = 1;
    if (ioctl(g_chn1_fd, VENC_IOCTL_ACTIVATE, &chn_id) < 0) {
        perror("ACTIVATE ch1");
        goto fail_unmap;
    }

    g_sub_active = 1;
    printf("[ak_rtsp] ch1 sub-stream ACTIVATE OK (%ux%u @%ufps kbps=%u)\n",
           SUB_ENC_WIDTH, SUB_ENC_HEIGHT, req.enc.fps, req.enc.max_kbps_vbrp);
    return 0;

fail_unmap:
    if (g_venc_sub_virt != MAP_FAILED) {
        munmap(g_venc_sub_virt, SUB_VENC_SIZE);
        g_venc_sub_virt = MAP_FAILED;
    }
fail:
    close(g_chn1_fd);
    g_chn1_fd = -1;
    g_sub_active = 0;
    return -1;
}
