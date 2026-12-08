#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <poll.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include "ak_rtsp.h"
#include "ak_ioctls.h"
#include "jpeg_enc.h"
#include "vi.h"

#define SUB_WIDTH   640
#define SUB_HEIGHT  360
#define TD_WIDTH    320
#define TD_HEIGHT   180

#define MAIN_BUF_SIZE  4481024  /* WS03 2304x1296 NV12 = 4478976, page-rounded */
#define SUB_BUF_SIZE   348160
#define TD_BUF_SIZE    90112

#define MAIN_FRAME_BYTES  (ENC_WIDTH * ENC_HEIGHT * 3 / 2)
#define SUB_FRAME_BYTES   (SUB_WIDTH * SUB_HEIGHT * 3 / 2)
#define TD_FRAME_BYTES    (TD_WIDTH  * TD_HEIGHT  * 3 / 2)

static pthread_mutex_t g_grab_lock = PTHREAD_MUTEX_INITIALIZER;

struct vi_isp_window vi_isp_window(void)
{
    return vi_isp_window_for(g_sensor_in_w, g_sensor_in_h, ENC_WIDTH, ENC_HEIGHT);
}

static int setup_channel_attrs(int fd, int is_main)
{
    struct vi_cmd_wrapper  cmd;
    struct vi_chn_res_hint pres;
    struct vi_fmt_wrapper  fmt;
    struct vi_crop_req     crop;
    uint32_t               crop_cap[11];
    /* 0x101 sets ak_isp's global input window (left/top in pad0[]); the
     * channel crops below are relative to it. */
    const struct vi_isp_window win = vi_isp_window();

    if (is_main) {
        memset(crop_cap, 0, sizeof(crop_cap));
        crop_cap[0] = 1;
        ioctl(fd, VI_IOCTL_G_CROP_CAP, crop_cap);
        ioctl(fd, VI_IOCTL_G_CROP_CAP, crop_cap);

        memset(&cmd, 0, sizeof(cmd));
        cmd.flag = 1; cmd.inner_cmd = VI_INNER_CHN_ENABLE; cmd.value = 0;
        if (ioctl(fd, VI_IOCTL_TUNNEL, &cmd) < 0) { perror("VI 0x106"); return -1; }

        memset(&pres, 0, sizeof(pres));
        pres.flag = 1; pres.inner_cmd = VI_INNER_CHN_PRES; pres.value = 0;
        pres.pad0[0] = win.left; pres.pad0[1] = win.top;
        pres.width = win.width; pres.height = win.height;
        if (ioctl(fd, VI_IOCTL_TUNNEL, &pres) < 0) { perror("VI 0x101"); return -1; }

        memset(&cmd, 0, sizeof(cmd));
        cmd.flag = 1; cmd.inner_cmd = VI_INNER_DONE_MODE; cmd.value = 1;
        if (ioctl(fd, VI_IOCTL_TUNNEL, &cmd) < 0) { perror("VI done_mode=1"); return -1; }

        memset(&cmd, 0, sizeof(cmd));
        cmd.flag = 1; cmd.inner_cmd = VI_INNER_SLICE_NUM; cmd.value = 3;
        if (ioctl(fd, VI_IOCTL_TUNNEL, &cmd) < 0) { perror("VI slice_num=3"); return -1; }

        memset(&cmd, 0, sizeof(cmd));
        cmd.flag = 1; cmd.inner_cmd = VI_INNER_BLOCK_NUM; cmd.value = 4;
        if (ioctl(fd, VI_IOCTL_TUNNEL, &cmd) < 0) { perror("VI block_num=4"); return -1; }

        memset(crop_cap, 0, sizeof(crop_cap));
        crop_cap[0] = 1;
        ioctl(fd, VI_IOCTL_G_CROP_CAP, crop_cap);

        memset(&crop, 0, sizeof(crop));
        crop.flag = 1; crop.left = 0; crop.top = 0;
        crop.width = win.width; crop.height = win.height;
        if (ioctl(fd, VI_IOCTL_S_CROP, &crop) < 0) { perror("VI S_CROP (main)"); return -1; }

        memset(&fmt, 0, sizeof(fmt));
        fmt.flag = 1; fmt.width = ENC_WIDTH; fmt.height = ENC_HEIGHT;
        fmt.pixelformat = VI_PIXFMT_NV12; fmt.field = 4;
        if (ioctl(fd, VI_IOCTL_S_FMT, &fmt) < 0) { perror("VI S_FMT (main)"); return -1; }

        memset(&cmd, 0, sizeof(cmd));
        cmd.flag = 1; cmd.inner_cmd = VI_INNER_BUF_SIZE; cmd.value = MAIN_BUF_SIZE;
        if (ioctl(fd, VI_IOCTL_TUNNEL, &cmd) < 0) { perror("VI buf_size (main)"); return -1; }

        printf("[ak_rtsp] VI main: mode=SLICE s=3 b=4 sensor=%dx%d window=%ux%u@%u,%u crop=%ux%u fmt=%ux%u buf=%u\n",
               g_sensor_in_w, g_sensor_in_h, (unsigned)win.width, (unsigned)win.height,
               (unsigned)win.left, (unsigned)win.top, (unsigned)win.width, (unsigned)win.height,
               ENC_WIDTH, ENC_HEIGHT, MAIN_BUF_SIZE);

    } else if (fd == g_vid_sub) {
        memset(&cmd, 0, sizeof(cmd));
        cmd.flag = 1; cmd.inner_cmd = VI_INNER_DONE_MODE; cmd.value = 0;
        ioctl(fd, VI_IOCTL_TUNNEL, &cmd);

        memset(crop_cap, 0, sizeof(crop_cap));
        crop_cap[0] = 1;
        ioctl(fd, VI_IOCTL_G_CROP_CAP, crop_cap);

        memset(&crop, 0, sizeof(crop));
        crop.flag = 1; crop.left = 0; crop.top = 0;
        crop.width = win.width; crop.height = win.height;
        if (ioctl(fd, VI_IOCTL_S_CROP, &crop) < 0) { perror("VI S_CROP (sub)"); return -1; }

        memset(&fmt, 0, sizeof(fmt));
        fmt.flag = 1; fmt.width = SUB_WIDTH; fmt.height = SUB_HEIGHT;
        fmt.pixelformat = VI_PIXFMT_NV12; fmt.field = 4;
        if (ioctl(fd, VI_IOCTL_S_FMT, &fmt) < 0) { perror("VI S_FMT (sub)"); return -1; }

        memset(&cmd, 0, sizeof(cmd));
        cmd.flag = 1; cmd.inner_cmd = VI_INNER_BUF_SIZE; cmd.value = SUB_BUF_SIZE;
        if (ioctl(fd, VI_IOCTL_TUNNEL, &cmd) < 0) { perror("VI buf_size (sub)"); return -1; }

        printf("[ak_rtsp] VI sub:  mode=FRAME crop=%ux%u fmt=%ux%u buf=%u\n",
               (unsigned)win.width, (unsigned)win.height, SUB_WIDTH, SUB_HEIGHT, SUB_BUF_SIZE);

    } else {
        memset(&cmd, 0, sizeof(cmd));
        cmd.flag = 1; cmd.inner_cmd = VI_INNER_DONE_MODE; cmd.value = 0;
        ioctl(fd, VI_IOCTL_TUNNEL, &cmd);

        memset(crop_cap, 0, sizeof(crop_cap));
        crop_cap[0] = 1;
        ioctl(fd, VI_IOCTL_G_CROP_CAP, crop_cap);

        memset(&crop, 0, sizeof(crop));
        crop.flag = 1; crop.left = 0; crop.top = 0;
        crop.width = win.width; crop.height = win.height;
        if (ioctl(fd, VI_IOCTL_S_CROP, &crop) < 0) { perror("VI S_CROP (TD)"); return -1; }

        memset(&fmt, 0, sizeof(fmt));
        fmt.flag = 1; fmt.width = TD_WIDTH; fmt.height = TD_HEIGHT;
        fmt.pixelformat = VI_PIXFMT_NV12; fmt.field = 4;
        if (ioctl(fd, VI_IOCTL_S_FMT, &fmt) < 0) { perror("VI S_FMT (TD)"); return -1; }

        memset(&cmd, 0, sizeof(cmd));
        cmd.flag = 1; cmd.inner_cmd = VI_INNER_BUF_SIZE; cmd.value = TD_BUF_SIZE;
        if (ioctl(fd, VI_IOCTL_TUNNEL, &cmd) < 0) { perror("VI buf_size (TD)"); return -1; }

        printf("[ak_rtsp] VI TD:   mode=FRAME crop=%ux%u fmt=%ux%u buf=%u\n",
               (unsigned)win.width, (unsigned)win.height, TD_WIDTH, TD_HEIGHT, TD_BUF_SIZE);
    }

    return 0;
}

/* Audit B F5: the sub stream is bound to VENC chn1, so a snapshot peeks into
 * a live DMA buffer with no DQBUF.  Sample four 32-byte spots at the bottom of
 * the frame before and after the copy: if the sensor wrote a new frame into
 * the buffer while we were copying, the tail changes and the copy is redone
 * (up to 3 tries).  Cost when clean: 256 bytes read plus one compare. */
#define SUB_TAIL_SAMPLES 4
#define SUB_TAIL_BYTES   32

static void sub_tail_sample(const uint8_t *src, uint8_t out[SUB_TAIL_SAMPLES][SUB_TAIL_BYTES])
{
    for (int i = 0; i < SUB_TAIL_SAMPLES; i++) {
        size_t off = SUB_FRAME_BYTES - (size_t)(SUB_TAIL_SAMPLES - i) * SUB_TAIL_BYTES;
        memcpy(out[i], src + off, SUB_TAIL_BYTES);
    }
}

static int sub_tail_same(const uint8_t *src, uint8_t got[SUB_TAIL_SAMPLES][SUB_TAIL_BYTES])
{
    for (int i = 0; i < SUB_TAIL_SAMPLES; i++) {
        size_t off = SUB_FRAME_BYTES - (size_t)(SUB_TAIL_SAMPLES - i) * SUB_TAIL_BYTES;
        if (memcmp(got[i], src + off, SUB_TAIL_BYTES) != 0) return 0;
    }
    return 1;
}

static int copy_sub_nv12(uint8_t *dst_nv12)
{
    if (!g_vi_sub_bufs[0] || g_vi_sub_bufs[0] == MAP_FAILED) return -1;
    struct vi_buffer buf;
    memset(&buf, 0, sizeof(buf));
    buf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;

    /* When sub-channel is kernel-bound to VENC chn1, avoid stealing buffers via DQBUF;
     * peek directly into the live DMA buffer after a brief settle if sub VENC is active. */
    int dqbuf_ok = 0;
    if (!g_sub_active)
        dqbuf_ok = (ioctl(g_vid_sub, VI_IOCTL_DQBUF, &buf) == 0);
    if (!dqbuf_ok) {
        buf.index = 0;
    }
    const uint8_t *src = g_vi_sub_bufs[buf.index];
    uint8_t before[SUB_TAIL_SAMPLES][SUB_TAIL_BYTES];
    for (int try = 0; try < 3; try++) {
        sub_tail_sample(src, before);
        memcpy(dst_nv12, src, SUB_FRAME_BYTES);
        if (sub_tail_same(src, before)) break;
        /* Torn by a concurrent frame write: copy again from the same buffer. */
    }
    if (dqbuf_ok) {
        buf.m_offset = g_vi_sub_mmap_offsets[buf.index];
        buf.length   = SUB_FRAME_BYTES;
        ioctl(g_vid_sub, VI_IOCTL_QBUF, &buf);
    }
    return 0;
}

/* Write an already-copied NV12 frame. Caller holds no grab lock. */
static int write_nv12(const char *path, const uint8_t *nv12)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "[ak_rtsp] grab: fopen %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (fwrite(nv12, 1, SUB_FRAME_BYTES, f) != SUB_FRAME_BYTES) {
        fprintf(stderr, "[ak_rtsp] grab: short write %s\n", path);
        fclose(f);
        return -1;
    }
    fclose(f);
    return 0;
}

/* One non-blocking VI DQBUF. Returns 1 and fills *seq on success, 0 if no
 * frame is ready, -1 on a hard error. If dst is non-NULL, copies the NV12
 * before requeue so the driver cannot overwrite it. */
static int vi_sub_dq_seq(uint32_t *seq, uint8_t *dst)
{
    struct vi_buffer buf;
    memset(&buf, 0, sizeof(buf));
    buf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    if (ioctl(g_vid_sub, VI_IOCTL_DQBUF, &buf) != 0) {
        if (errno == EAGAIN || errno == EINTR) return 0;
        return -1;
    }
    *seq = buf.sequence;
    if (dst && buf.index < VI_SUB_BUF_COUNT &&
        g_vi_sub_bufs[buf.index] && g_vi_sub_bufs[buf.index] != MAP_FAILED)
        memcpy(dst, g_vi_sub_bufs[buf.index], SUB_FRAME_BYTES);
    if (buf.index < VI_SUB_BUF_COUNT) {
        buf.m_offset = g_vi_sub_mmap_offsets[buf.index];
        buf.length   = SUB_FRAME_BYTES;
        ioctl(g_vid_sub, VI_IOCTL_QBUF, &buf);
    }
    return 1;
}

/* venc GET_STREAM sequence. Returns 1 if the driver handed back a frame
 * (len > 0), 0 if none is ready, -1 on a hard error. */
static int venc_grab_seq(int fd, int chn, int width, int height, int32_t *seq)
{
    if (fd < 0) return 0;
    struct venc_stream_req req;
    memset(&req, 0, sizeof(req));
    req.chn_id = chn;
    req.len    = venc_max_frame_size(width, height);
    if (ioctl(fd, VENC_IOCTL_GET_STREAM, &req) != 0) {
        if (errno == EAGAIN || errno == EINTR) return 0;
        return -1;
    }
    int32_t got = req.seq_no;
    int len = req.len;
    ioctl(fd, VENC_IOCTL_RELEASE_STREAM, &req);
    if (len <= 0) return 0;
    *seq = got;
    return 1;
}

int vi_grab_sub_frame_wait(const char *path, int timeout_ms)
{
    if (!path || !path[0]) {
        fprintf(stderr, "[ak_rtsp] grab: empty path\n");
        return -1;
    }
    if (g_vid_sub < 0 || !g_vi_sub_bufs[0] || g_vi_sub_bufs[0] == MAP_FAILED) {
        fprintf(stderr, "[ak_rtsp] grab: sub channel not mapped\n");
        fflush(stderr);
        return -1;
    }
    if (timeout_ms < 200) timeout_ms = 200;

    int saw_vi = 0, saw_venc = 0;
    uint32_t vi_seq0 = 0;
    int32_t venc_seq0 = 0;
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    while (1) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        int waited = (int)((now.tv_sec - t0.tv_sec) * 1000 +
                           (now.tv_nsec - t0.tv_nsec) / 1000000);
        if (waited >= timeout_ms) break;
        int slice = timeout_ms - waited;
        if (slice > 200) slice = 200;

        struct pollfd pfd = { .fd = g_vid_sub, .events = POLLIN };
        int pr = poll(&pfd, 1, slice);
        if (pr < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "[ak_rtsp] grab: poll: %s\n", strerror(errno));
            fflush(stderr);
            return -1;
        }

        if (pr > 0) {
            uint32_t seq = 0;
            uint8_t *nv12 = malloc(SUB_FRAME_BYTES);
            if (!nv12) return -1;
            int dq = vi_sub_dq_seq(&seq, nv12);
            if (dq < 0) {
                /* Not a capture device, or the driver rejected DQBUF.
                 * Keep waiting on the venc sequence; do not treat one
                 * ENOTTY as a filled frame. */
                free(nv12);
            } else if (dq > 0 && saw_vi && seq != vi_seq0) {
                int wr = write_nv12(path, nv12);
                free(nv12);
                if (wr == 0)
                    fprintf(stderr, "[ak_rtsp] grab: VI sequence %u -> %u\n", vi_seq0, seq);
                fflush(stderr);
                return wr;
            } else {
                if (dq > 0 && !saw_vi) {
                    vi_seq0 = seq;
                    saw_vi = 1;
                }
                free(nv12);
            }
        }

        int32_t vseq = 0;
        int vs = venc_grab_seq(g_chn0_fd, 0, ENC_WIDTH, ENC_HEIGHT, &vseq);
        if (vs <= 0 && g_sub_active)
            vs = venc_grab_seq(g_chn1_fd, 1, SUB_WIDTH, SUB_HEIGHT, &vseq);
        if (vs > 0) {
            if (!saw_venc) {
                venc_seq0 = vseq;
                saw_venc = 1;
            } else if (vseq != venc_seq0) {
                int wr = vi_grab_sub_frame(path);
                if (wr == 0)
                    fprintf(stderr, "[ak_rtsp] grab: venc sequence %d -> %d\n", venc_seq0, vseq);
                else
                    fprintf(stderr, "[ak_rtsp] grab: venc sequence advanced but sub copy failed\n");
                fflush(stderr);
                return wr;
            }
        }
    }

    fprintf(stderr,
            "[ak_rtsp] --grab-then-exit: no frame within %d ms "
            "(poll/DQBUF timeout or sequence never advanced)\n",
            timeout_ms);
    fflush(stderr);
    return -1;
}

int vi_grab_sub_frame(const char *path)
{
    pthread_mutex_lock(&g_grab_lock);
    uint8_t *nv12 = malloc(SUB_FRAME_BYTES);
    if (!nv12) { pthread_mutex_unlock(&g_grab_lock); return -1; }
    if (copy_sub_nv12(nv12) != 0) {
        free(nv12);
        pthread_mutex_unlock(&g_grab_lock);
        return -1;
    }
    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(nv12, 1, SUB_FRAME_BYTES, f);
        fclose(f);
    }
    free(nv12);
    pthread_mutex_unlock(&g_grab_lock);
    return f ? 0 : -1;
}

int vi_capture_sub_jpeg(const char *path, int quality, int grayscale, size_t *out_bytes)
{
    pthread_mutex_lock(&g_grab_lock);
    uint8_t *nv12 = malloc(SUB_FRAME_BYTES);
    size_t jcap = SUB_WIDTH * SUB_HEIGHT + 8192;
    uint8_t *jbuf = malloc(jcap);
    if (!nv12 || !jbuf) {
        free(nv12); free(jbuf);
        pthread_mutex_unlock(&g_grab_lock);
        return -1;
    }
    if (copy_sub_nv12(nv12) != 0) {
        free(nv12); free(jbuf);
        pthread_mutex_unlock(&g_grab_lock);
        return -1;
    }
    const uint8_t *y  = nv12;
    const uint8_t *uv = nv12 + (SUB_WIDTH * SUB_HEIGHT);
    size_t jlen = jpeg_encode_nv12(y, SUB_WIDTH, uv, SUB_WIDTH,
                                   SUB_WIDTH, SUB_HEIGHT, quality, grayscale,
                                   jbuf, jcap);
    free(nv12);
    if (jlen == 0) {
        free(jbuf);
        pthread_mutex_unlock(&g_grab_lock);
        return -1;
    }

    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f || fwrite(jbuf, 1, jlen, f) != jlen) {
        if (f) fclose(f);
        unlink(tmp);
        free(jbuf);
        pthread_mutex_unlock(&g_grab_lock);
        return -1;
    }
    fclose(f);
    free(jbuf);
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        pthread_mutex_unlock(&g_grab_lock);
        return -1;
    }
    if (out_bytes) *out_bytes = jlen;
    pthread_mutex_unlock(&g_grab_lock);
    return 0;
}

int vi_set_channel_attr(void)
{
    if (setup_channel_attrs(g_vid_main, 1) < 0) return -1;
    if (setup_channel_attrs(g_vid_sub,  0) < 0) return -1;
    if (setup_channel_attrs(g_vid_td,   0) < 0) return -1;
    return 0;
}

static int setup_channel_bufs(int fd, int count,
                              void **bufs, uint32_t *sizes,
                              uint32_t *mmap_offsets,
                              uint32_t qbuf_frame_bytes,
                              const char *name)
{
    struct vi_reqbufs reqbufs;
    struct vi_buffer  buf;
    uint32_t          local_offsets[8];
    uint32_t         *offsets = mmap_offsets ? mmap_offsets : local_offsets;
    int               i;

    memset(&reqbufs, 0, sizeof(reqbufs));
    reqbufs.count  = count;
    reqbufs.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    reqbufs.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VI_IOCTL_REQBUFS, &reqbufs) < 0) {
        perror("VI_IOCTL_REQBUFS"); return -1;
    }

    for (i = 0; i < count; i++) {
        memset(&buf, 0, sizeof(buf));
        buf.index  = i;
        buf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VI_IOCTL_QUERYBUF, &buf) < 0) {
            perror("VI_IOCTL_QUERYBUF"); return -1;
        }
        sizes[i]   = buf.length;
        offsets[i] = buf.m_offset;
        bufs[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE,
                       MAP_SHARED, fd, buf.m_offset);
        if (bufs[i] == MAP_FAILED) {
            perror("mmap vi buf"); return -1;
        }
        printf("[ak_rtsp] VI %s buf[%d]: size=%u mmap_off=0x%x virt=%p\n",
               name, i, buf.length, buf.m_offset, bufs[i]);
    }

    for (i = 0; i < count; i++) {
        memset(&buf, 0, sizeof(buf));
        buf.index    = i;
        buf.type     = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory   = V4L2_MEMORY_MMAP;
        buf.m_offset = offsets[i];
        buf.length   = qbuf_frame_bytes;
        if (ioctl(fd, VI_IOCTL_QBUF, &buf) < 0) {
            perror("VI_IOCTL_QBUF"); return -1;
        }
    }
    return 0;
}

int vi_start_capture(void)
{
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

    ioctl(g_vid_main, VI_IOCTL_STREAMOFF, &type);
    ioctl(g_vid_sub,  VI_IOCTL_STREAMOFF, &type);
    ioctl(g_vid_td,   VI_IOCTL_STREAMOFF, &type);

    if (setup_channel_bufs(g_vid_main, VI_BUF_COUNT,
                           g_vi_bufs, g_vi_buf_sizes, NULL,
                           MAIN_FRAME_BYTES, "Main") < 0) return -1;

    if (setup_channel_bufs(g_vid_sub, VI_SUB_BUF_COUNT,
                           g_vi_sub_bufs, g_vi_sub_buf_sizes, g_vi_sub_mmap_offsets,
                           SUB_FRAME_BYTES, "Sub") < 0) return -1;

    if (setup_channel_bufs(g_vid_td, VI_TD_BUF_COUNT,
                           g_vi_td_bufs, g_vi_td_buf_sizes, NULL,
                           TD_FRAME_BYTES, "TD") < 0) return -1;

    if (ioctl(g_vid_main, VI_IOCTL_STREAMON, &type) < 0) { perror("STREAMON main"); return -1; }
    if (ioctl(g_vid_sub,  VI_IOCTL_STREAMON, &type) < 0) { perror("STREAMON sub");  return -1; }
    if (ioctl(g_vid_td,   VI_IOCTL_STREAMON, &type) < 0) { perror("STREAMON TD");   return -1; }

    printf("[ak_rtsp] VI main/sub/TD STREAMON OK\n");
    return 0;
}
