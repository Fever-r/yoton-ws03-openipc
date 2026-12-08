#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <linux/sockios.h>   /* TIOCOUTQ: unsent bytes in the TCP socket */
#include <stdint.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdarg.h>
#include <smolrtsp.h>
#include <smolrtsp/types/rtcp.h>
#include <interface99.h>
#include <datatype99.h>

#include "ak_rtsp.h"
#include "rtsp_auth.h"
#include <strings.h>
#include "ak_ioctls.h"
#include "audio.h"
#include "g711.h"
#include "rtsp.h"
#include "nal_split.h"
#include "pump_sched.h"
#include "pts_reg.h"
#include "venc.h"

/* -------------------------------------------------------------------------
 * Shared A/V capture timeline.
 *
 * Every video frame and every audio period is stamped with CLOCK_MONOTONIC.
 * One (CLOCK_REALTIME, CLOCK_MONOTONIC) anchor converts any stamp to an NTP
 * timestamp, so the RTP timestamps of both streams and the RTCP Sender Report
 * (NTP <-> RTP pair) all refer to the same instant.  Without this, audio
 * started at rand() and video at the kernel's VENC ms counter: two unrelated
 * clocks that could only be guessed at by the player.
 * ------------------------------------------------------------------------- */
static pthread_once_t g_clock_once = PTHREAD_ONCE_INIT;
static uint64_t       g_anchor_mono_us;
static uint64_t       g_anchor_rt_us;

static void clock_anchor_init(void)
{
    struct timespec m, r;
    clock_gettime(CLOCK_MONOTONIC, &m);
    clock_gettime(CLOCK_REALTIME, &r);
    g_anchor_mono_us = (uint64_t)m.tv_sec * 1000000ull + (uint64_t)m.tv_nsec / 1000ull;
    g_anchor_rt_us   = (uint64_t)r.tv_sec * 1000000ull + (uint64_t)r.tv_nsec / 1000ull;
}

static void clock_anchor(void)
{
    pthread_once(&g_clock_once, clock_anchor_init);
}

static uint64_t mono_now_us(void)
{
    struct timespec m;
    clock_gettime(CLOCK_MONOTONIC, &m);
    return (uint64_t)m.tv_sec * 1000000ull + (uint64_t)m.tv_nsec / 1000ull;
}

static uint32_t mono_to_rtp(uint64_t mono_us, uint32_t clock_rate)
{
    uint64_t d = mono_us - g_anchor_mono_us;
    return (uint32_t)((d * (uint64_t)clock_rate) / 1000000ull);
}

static void mono_to_ntp(uint64_t mono_us, uint32_t *ntp_sec, uint32_t *ntp_frac)
{
    uint64_t rt_us = g_anchor_rt_us + (mono_us - g_anchor_mono_us);
    uint64_t sec   = rt_us / 1000000ull;
    uint64_t us    = rt_us % 1000000ull;
    *ntp_sec  = (uint32_t)sec + 2208988800u;
    *ntp_frac = (uint32_t)((us << 32) / 1000000ull);
}

/* Video capture instants come from the encoder's own millisecond timestamp
 * (the kernel VENC frame time), mapped once into CLOCK_MONOTONIC.  Using the
 * raw timestamp instead of the moment userspace happened to pull the frame
 * keeps the RTP cadence at the encoder's clean 33.3 ms; a pull-time stamp
 * picked up 4 ms poll jitter (measured: 49 ms max gap vs 34 ms with the
 * kernel stamp) and would leak that jitter into playback and into the SR. */
static pthread_mutex_t g_ms_lock = PTHREAD_MUTEX_INITIALIZER;
/* One (ms base, mono base) pair PER CHANNEL: ch1 (sub) starts later than ch0 and
 * its first timestamp used to reset the single shared base, which jumped every
 * already-running ch0 client's RTP timeline backwards (overhaul ov2). */
#define VENC_CLOCK_CHANNELS 2
static int      g_ms_init[VENC_CLOCK_CHANNELS];
static uint64_t g_ms_base_ms[VENC_CLOCK_CHANNELS];
static uint64_t g_ms_base_mono_us[VENC_CLOCK_CHANNELS];

static uint64_t venc_ms_to_mono(int chn, uint64_t ms_ts)
{
    if (ms_ts == 0) return mono_now_us();
    if (chn < 0 || chn >= VENC_CLOCK_CHANNELS) chn = 0;
    pthread_mutex_lock(&g_ms_lock);
    if (!g_ms_init[chn] || (int64_t)ms_ts < (int64_t)g_ms_base_ms[chn]) {
        g_ms_base_ms[chn]      = ms_ts;
        g_ms_base_mono_us[chn] = mono_now_us();
        g_ms_init[chn]         = 1;
    }
    int64_t delta_ms = (int64_t)ms_ts - (int64_t)g_ms_base_ms[chn];
    uint64_t mono_us = g_ms_base_mono_us[chn] + (uint64_t)delta_ms * 1000ull;
    pthread_mutex_unlock(&g_ms_lock);
    return mono_us;
}

/* -------------------------------------------------------------------------
 * FullFdWriter: per-client coalescing writer for TCP-interleaved sockets.
 *
 * Before 2026-11-29 every interleaved packet was its own write(): a 300 KB
 * IDR cost ~255 syscalls, the socket started at a 16 KB send buffer and
 * TCP_NODELAY was never set, so the tail segment of every frame waited for an
 * ACK, and an EAGAIN parked the whole client thread in poll(POLLOUT, 2000) -
 * audio and RTCP included, for up to a whole GOP.
 *
 * The writer now owns a 16 KB userspace buffer and pushes it:
 *   - when it is full (16 KB = ~11 MSS, so one flush per 16 KB of a burst),
 *   - at the end of every access unit (send_next_video_frame),
 *   - after every audio packet (the 32 ms cadence must not queue behind video),
 *   - before any RTCP frame or RTSP reply (framing stays in order).
 * That turns 255 writes/IDR into ~19 and, with TCP_NODELAY, the frame tail
 * leaves immediately instead of waiting an RTT.
 *
 * A full buffer no longer disappears into a 2 s poll: flush() polls POLLOUT
 * for 10 ms at a time and keeps whatever the socket did not take, so the
 * caller regains control between 16 KB batches. A client that accepts no
 * byte at all for 4 s is dropped (a clean close, not a wedged thread).
 * ------------------------------------------------------------------------- */
#define FWRITER_BUF       16384
#define FWRITER_POLL_MS   10
#define FWRITER_STALL_MS  4000

typedef struct {
    int      fd;
    size_t   used;
    uint64_t last_progress_ms;   /* last instant the socket accepted a byte */
    uint8_t  buf[FWRITER_BUF];   /* whole interleaved frames only           */
} FullFdWriter;

static uint64_t fw_now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000ull + (uint64_t)t.tv_nsec / 1000000ull;
}

/* Push what the socket will take right now.
 * 0 = buffer empty, 1 = bytes still pending, -1 = dead socket or 4 s stall. */
static int fw_flush(FullFdWriter *fw)
{
    size_t off = 0;
    while (off < fw->used) {
        ssize_t n = write(fw->fd, fw->buf + off, fw->used - off);
        if (n > 0) {
            off += (size_t)n;
            fw->last_progress_ms = fw_now_ms();
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pw = { .fd = fw->fd, .events = POLLOUT };
            if (poll(&pw, 1, FWRITER_POLL_MS) > 0) continue;
            break;                       /* still full: keep the tail */
        }
        return -1;
    }
    if (off > 0) {
        if (off < fw->used) memmove(fw->buf, fw->buf + off, fw->used - off);
        fw->used -= off;
    }
    if (fw->used == 0) {
        fw->last_progress_ms = fw_now_ms();
        return 0;
    }
    if (fw_now_ms() - fw->last_progress_ms > FWRITER_STALL_MS) return -1;
    return 1;
}

/* Drain everything, in 10 ms slices, while the client keeps accepting. */
static int fw_flush_all(FullFdWriter *fw)
{
    int r;
    while ((r = fw_flush(fw)) == 1) {
        if (fw_now_ms() - fw->last_progress_ms > FWRITER_STALL_MS) return -1;
    }
    return r < 0 ? -1 : 0;
}

/* Stage 6d: push what the socket takes RIGHT NOW and return - never poll(), so
 * a stalled video socket can no longer hold the thread (and the audio that is
 * due every 32 ms) hostage.
 *   0 = buffer empty, 1 = bytes remain (still inside the stall budget),
 *  -1 = dead socket or nothing accepted for FWRITER_STALL_MS. */
static int fw_flush_nb(FullFdWriter *fw)
{
    size_t off = 0;
    while (off < fw->used) {
        ssize_t n = write(fw->fd, fw->buf + off, fw->used - off);
        if (n > 0) {
            off += (size_t)n;
            fw->last_progress_ms = fw_now_ms();
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        return -1;
    }
    if (off > 0) {
        if (off < fw->used) memmove(fw->buf, fw->buf + off, fw->used - off);
        fw->used -= off;
    }
    if (fw->used == 0) {
        fw->last_progress_ms = fw_now_ms();
        return 0;
    }
    if (fw_now_ms() - fw->last_progress_ms > FWRITER_STALL_MS) return -1;
    return 1;
}

static void fw_init(FullFdWriter *fw, int fd)
{
    fw->fd = fd;
    fw->used = 0;
    fw->last_progress_ms = fw_now_ms();
}

static ssize_t FullFdWriter_write(VSelf, CharSlice99 data) {
    VSELF(FullFdWriter);
    size_t off = 0;
    while (off < data.len) {
        if (self->used == sizeof self->buf) {
            /* Keep the pending tail; wait only as long as the stall budget
             * allows, in 10 ms slices, so a stuck client is dropped cleanly
             * instead of holding the thread for 2 s per packet. */
            int r;
            while ((r = fw_flush(self)) == 1) {
                if (fw_now_ms() - self->last_progress_ms > FWRITER_STALL_MS)
                    return -1;
            }
            if (r < 0) return -1;
        }
        size_t room = sizeof self->buf - self->used;
        size_t n = (data.len - off < room) ? data.len - off : room;
        memcpy(self->buf + self->used, data.ptr + off, n);
        self->used += n;
        off += n;
    }
    return (ssize_t)data.len;
}
static void FullFdWriter_lock(VSelf) { VSELF(FullFdWriter); (void)self; }
static void FullFdWriter_unlock(VSelf) { VSELF(FullFdWriter); (void)self; }
static size_t FullFdWriter_filled(VSelf) { VSELF(FullFdWriter); return self->used; }
static int FullFdWriter_vwritef(VSelf, const char *restrict fmt, va_list ap) {
    VSELF(FullFdWriter);
    /* RTSP replies travel on the same TCP connection: drain the interleaved
     * bytes first so a reply can never land inside a pending frame. */
    if (fw_flush_all(self) < 0) return -1;
    return vdprintf(self->fd, fmt, ap);
}
static int FullFdWriter_writef(VSelf, const char *restrict fmt, ...) {
    VSELF(FullFdWriter);
    va_list ap;
    va_start(ap, fmt);
    const int ret = FullFdWriter_vwritef(self, fmt, ap);
    va_end(ap);
    return ret;
}
impl(SmolRTSP_Writer, FullFdWriter);

/* -------------------------------------------------------------------------
 * Multi-client VENC frame pump & fan-out buffer (Main ch0 + Sub ch1)
 * Keeps DMA hold times minimal and allows concurrent /main + /sub viewers.
 *
 * Each channel keeps the last FANOUT_FRAMES encoded frames in one byte ring
 * (frames stored whole; one that does not fit before the end starts again at
 * offset 0). A client thread that falls behind - typically while one ~300 KB
 * IDR is still draining into a Wi-Fi TCP socket - catches up from the ring
 * frame by frame, so no frame (and no RTP timestamp) is skipped.
 *
 * The old fan-out held only 4 frames (133 ms at 30 fps). Pushing a ~300 KB
 * IDR took ~170-330 ms, the client jumped to the newest frame, dropped 4-9
 * P-frames and left a 166-334 ms hole after every IDR (d9h/d9i lab,
 * 2026-11-29: 11 overruns = 11 gaps). If a client is still behind by more
 * than the ring holds, it now waits for the next IDR instead of resuming in
 * the middle of a GOP with missing references.
 * ------------------------------------------------------------------------- */
#define FANOUT_FRAMES    64       /* index depth: 2.1 s at 30 fps            */
#define MAIN_RING_BYTES  1572864  /* 1.5 MB: one 640 KB IDR + >2 s of P data */
#define SUB_RING_BYTES   393216   /* 384 KB                                  */
#define MAX_MAIN_FRAME   655360  /* 640 KB max I-frame for 2304x1296 */
#define MAX_SUB_FRAME    163840  /* 160 KB max I-frame for 640x360 */
#define MAX_CLIENTS      4
/* Stage 6d: per-client frame buffer.  64 KB on PLAY, grown in 64 KB steps to
 * the frame actually fetched (never past the channel's maximum), instead of
 * every client holding 640 KB of a 64 MB device for its whole session. */
#define SCRATCH_INIT     65536
#define SCRATCH_STEP     65536
/* A new viewer starts at a held IDR only when that IDR is recent enough for
 * the audio ring (512 ms) to reach the same capture instant.  An older IDR
 * would make video start seconds before audio; waiting for the next IDR costs
 * at most one GOP and keeps the first audio period within a few ms of the
 * first video frame. */
#define STARTUP_IDR_MAX_AGE_US 400000ull

typedef struct {
    uint64_t pos;      /* logical byte position of the frame start */
    uint64_t mono_us;  /* CLOCK_MONOTONIC capture instant               */
    uint32_t len;
    uint32_t rtp_ts;
    uint32_t seq;
    int      is_idr;
} FanoutFrame;

typedef struct {
    pthread_mutex_t lock;
    uint32_t        write_seq;          /* frames written so far            */
    uint64_t        write_pos;          /* logical end of the last frame    */
    uint8_t        *ring;
    uint32_t        ring_bytes;
    FanoutFrame     idx[FANOUT_FRAMES];
    uint32_t        overruns;           /* clients that had to wait for IDR */
    /* Frames with seq < contig_from precede a span the idle path dropped
     * without indexing; an IDR below it has no contiguous followers. */
    uint32_t        contig_from;
    /* Cached IDR header (SPS+PPS) so newly connected clients don't lack parameter sets */
    uint8_t         sps_pps[256];
    size_t          sps_pps_len;
} ChannelFanout;

static ChannelFanout g_fanout[2];
static volatile int  g_pump_running = 0;
static pthread_t     g_pump_tid;
static volatile int  g_active_clients = 0;

/* -------------------------------------------------------------------------
 * Per-channel VENC discontinuity counters (ov8 soak audit §4).
 *
 * The encoder hands each frame a sequence number and a millisecond timestamp.
 * A 67/68 ms step on /sub is exactly one missing 33 ms frame period, but the
 * old pump could not say WHERE it went: a frame it failed to index was
 * released silently, and seq_no was never looked at. These counters separate
 * the three cases the audit asked for:
 *
 *   silent_drops  the pump itself could not index this frame
 *   seq_gaps      the encoder's seq_no skipped, i.e. the frame never reached
 *                 this process (encoder or kernel-queue drop)
 *   ts_gaps       seq_no was continuous but time jumped, i.e. the encoder
 *                 produced no frame for one period
 *
 * Printf volume is bounded (first 5 drops, first 10 gaps per channel, per
 * process) so a pathological stream cannot fill the 16 KB log tail that the
 * overnight soak reads. rtsp_get_venc_stats() is the machine-readable form.
 * ------------------------------------------------------------------------- */
#define VENC_TS_GAP_MS 60

typedef struct {
    int      seq_valid;
    uint32_t seq;
    int      ts_valid;
    uint64_t ts_ms;
} VencPrev;

static struct {
    uint32_t silent_drops;
    uint32_t seq_gaps;
    uint32_t ts_gaps;
} g_venc_stats[VENC_CLOCK_CHANNELS];
static VencPrev        g_venc_prev[VENC_CLOCK_CHANNELS];
static pthread_mutex_t g_venc_stats_lock = PTHREAD_MUTEX_INITIALIZER;

/* ch1 (/sub) timestamp regularizer - see pts_reg.h.
 *
 * ak_isp.ko stamps ONE shared capture time at frame start.  ch0 is sent from
 * that IRQ, but ch1 (FRAME mode) copies the stamp in frame-done, so a kernel
 * IRQ-off section that delays frame-start past vertical blanking makes frame
 * N and frame N+1 carry the same T(N+1): seq_no stays continuous, nothing is
 * dropped, and /sub shows a (66-70 ms, 0.0 ms) PTS pair.  The regularizer
 * keeps ch1's RTP timeline on the learned frame period, rejects the displaced
 * stamp, and stays strictly monotonic.  venc_note_frame() still receives the
 * RAW kernel ms timestamp, so venc.ch1_ts_gaps keeps counting the real ISP
 * displacement; only the value used for mono_us/rtp_ts/RTCP changes.
 * Only the single pump thread touches this state. */
static pts_reg_t g_pts_reg_ch1;

void rtsp_get_venc_stats(rtsp_venc_stats_t *ch0, rtsp_venc_stats_t *ch1)
{
    pthread_mutex_lock(&g_venc_stats_lock);
    if (ch0) {
        ch0->silent_drops = g_venc_stats[0].silent_drops;
        ch0->seq_gaps     = g_venc_stats[0].seq_gaps;
        ch0->ts_gaps      = g_venc_stats[0].ts_gaps;
    }
    if (ch1) {
        ch1->silent_drops = g_venc_stats[1].silent_drops;
        ch1->seq_gaps     = g_venc_stats[1].seq_gaps;
        ch1->ts_gaps      = g_venc_stats[1].ts_gaps;
    }
    pthread_mutex_unlock(&g_venc_stats_lock);
}

/* Move the per-channel baseline and, when count != 0, account for a gap.
 * count == 0 is used for frames the pump skipped on purpose (no viewer) and
 * for frames it silently dropped, so one lost frame is never counted twice. */
static void venc_note_frame(int chn, uint32_t seq_no, uint64_t ms_ts, int count)
{
    unsigned  seq_hit = 0, ts_hit = 0;
    uint32_t  seq_prev = 0, seq_cur = seq_no;
    int32_t   seq_delta = 0;
    long long ts_delta = 0;

    pthread_mutex_lock(&g_venc_stats_lock);
    VencPrev *p = &g_venc_prev[chn];
    if (p->seq_valid) {
        /* int32 subtraction handles a uint32 seq_no wrap: a normal step stays
         * small and positive, a wrap is still +1. */
        seq_delta = (int32_t)(seq_no - p->seq);
        if (count && seq_delta > 1) {
            seq_prev = p->seq;
            seq_hit  = ++g_venc_stats[chn].seq_gaps;
        }
    }
    p->seq = seq_no;
    p->seq_valid = 1;
    if (ms_ts != 0) {
        if (p->ts_valid) {
            ts_delta = (long long)(ms_ts - p->ts_ms);
            if (count && ts_delta > VENC_TS_GAP_MS)
                ts_hit = ++g_venc_stats[chn].ts_gaps;
        }
        p->ts_ms = ms_ts;
        p->ts_valid = 1;
    }
    pthread_mutex_unlock(&g_venc_stats_lock);

    if (seq_hit && seq_hit <= 10)
        printf("[rtsp] ch%d seq gap #%u at %llu ms: seq %u -> %u (lost %d), "
               "ts delta %lld ms\n",
               chn, seq_hit, fw_now_ms(), seq_prev, seq_cur,
               (int)(seq_delta - 1), ts_delta);
    if (ts_hit && ts_hit <= 10)
        printf("[rtsp] ch%d ts gap #%u at %llu ms: ts delta %lld ms, "
               "seq delta %d\n",
               chn, ts_hit, fw_now_ms(), ts_delta, (int)seq_delta);
}

/* A GET_STREAM result the pump cannot index: offset outside the DMA ring,
 * empty frame, or larger than this channel's slot. The frame is released
 * unsent; the baseline still moves so the following frame is not reported as
 * a second, unrelated seq gap. */
static void venc_note_silent_drop(int chn, uint32_t off, uint32_t flen,
                                  uint32_t ring_size, size_t slot_cap,
                                  uint32_t seq_no, uint64_t ms_ts)
{
    unsigned n;
    pthread_mutex_lock(&g_venc_stats_lock);
    n = ++g_venc_stats[chn].silent_drops;
    pthread_mutex_unlock(&g_venc_stats_lock);
    if (n <= 5)
        printf("[rtsp] ch%d silent frame drop #%u at %llu ms: off=%u flen=%u "
               "ring=%u slot_cap=%zu seq=%u\n",
               chn, n, fw_now_ms(), off, flen, ring_size, slot_cap, seq_no);
    venc_note_frame(chn, seq_no, ms_ts, 0);
}

static int poll_one_venc(int chn, int fd, void *ring_virt, uint32_t ring_phys,
                         uint32_t ring_size, size_t slot_cap)
{
    if (fd < 0 || ring_virt == MAP_FAILED) return 0;

    struct venc_stream_req req;
    memset(&req, 0, sizeof(req));
    req.chn_id = (uint32_t)chn;
    req.len    = venc_max_frame_size(chn == 0 ? ENC_WIDTH : SUB_ENC_WIDTH,
                                     chn == 0 ? ENC_HEIGHT : SUB_ENC_HEIGHT);

    if (ioctl(fd, VENC_IOCTL_GET_STREAM, &req) < 0)
        return 0;

    uint32_t off = req.frame_offset - ring_phys;
    uint32_t flen = (uint32_t)req.len;
    ChannelFanout *cf = &g_fanout[chn];
    int is_idr = (req.frame_type_raw == FRAME_TYPE_I) ? 1 : 0;
    uint64_t ms_ts = (uint64_t)req.ts_hi << 32 | (uint64_t)(uint32_t)req.ts_lo;

    /* ov8 soak audit §4: account for a frame this pump cannot index instead
     * of releasing it with no trace. */
    if (!(off < ring_size && flen > 0 && flen <= slot_cap))
        venc_note_silent_drop(chn, off, flen, ring_size, slot_cap,
                              (uint32_t)req.seq_no, ms_ts);

    /* SPS/PPS cache (Audit A F4): scan the DMA buffer *before* taking the
     * fan-out lock and stop at the first VCL NAL, so the lock covers only a
     * few hundred bytes instead of a 300 KB walk.  Only the head of an IDR
     * can carry parameter sets, and the scan window is bounded (a start code
     * cannot hide past it in any conformant stream this encoder emits). */
    uint8_t sps_tmp[256];
    size_t  sps_len = 0;
    if (is_idr && flen > 0 && off < ring_size) {
        uint8_t head[2048];
        size_t  want = flen < sizeof head ? flen : sizeof head;
        if (off + want > ring_size) {
            size_t first = ring_size - off;
            memcpy(head, (const char *)ring_virt + off, first);
            memcpy(head + first, ring_virt, want - first);
        } else {
            memcpy(head, (const char *)ring_virt + off, want);
        }
        sps_len = nal_scan_sps_pps(head, want, sps_tmp, sizeof sps_tmp);
    }

    if (off < ring_size && flen > 0 && flen <= slot_cap) {
        /* Stage 6d idle path: with no viewer connected, drain the kernel ring
         * (GET/RELEASE below) and keep the SPS/PPS cache fresh, but do not copy
         * a 300 KB IDR into a ring nobody reads.  One frame is always copied
         * first, so sps_pps is populated before this can trigger. */
        if (g_active_clients == 0 && cf->sps_pps_len > 0) {
            /* The skipped frame leaves a hole in the index: mark it so a
             * later viewer never reuses an IDR from before the hole. */
            pthread_mutex_lock(&cf->lock);
            cf->contig_from = cf->write_seq;
            pthread_mutex_unlock(&cf->lock);
            /* Intentional skip, not a lost frame: move the baseline so the
             * next indexed frame does not report a seq/ts gap. */
            venc_note_frame(chn, (uint32_t)req.seq_no, ms_ts, 0);
            /* No viewer, no timeline to keep: the next indexed frame resyncs
             * to its own raw stamp (its seq_delta is > 1 anyway). */
            if (chn == 1)
                pts_reg_skip(&g_pts_reg_ch1);
            ioctl(fd, VENC_IOCTL_RELEASE_STREAM, &req);
            return 1;
        }
        pthread_mutex_lock(&cf->lock);
        /* Frames are stored whole: one that would straddle the end of the
         * byte ring starts at offset 0 instead (the tail bytes are skipped). */
        uint64_t start = cf->write_pos;
        uint32_t phys  = (uint32_t)(start % cf->ring_bytes);
        if (phys + flen > cf->ring_bytes) {
            start += cf->ring_bytes - phys;
            phys = 0;
        }
        uint8_t *dst = cf->ring + phys;
        if (off + flen > ring_size) {
            uint32_t first = ring_size - off;
            memcpy(dst, (const char *)ring_virt + off, first);
            memcpy(dst + first, ring_virt, flen - first);
        } else {
            memcpy(dst, (const char *)ring_virt + off, flen);
        }
        uint64_t mono_us = venc_ms_to_mono(chn, ms_ts);
        /* ch1 only: replace a displaced kernel stamp with a monotonic
         * cadence on the learned frame period (pts_reg.h).  ch0 is sent from
         * the frame-start IRQ and has never needed this. */
        if (chn == 1) {
            uint32_t was = g_pts_reg_ch1.regularized;
            mono_us = (uint64_t)pts_reg_update(&g_pts_reg_ch1,
                                               (uint32_t)req.seq_no,
                                               (int64_t)mono_us);
            /* Bounded log: the first 3 hits, then every 1000th. */
            if (g_pts_reg_ch1.regularized != was &&
                (g_pts_reg_ch1.regularized <= 3 ||
                 g_pts_reg_ch1.regularized % 1000 == 0))
                printf("[rtsp] ch1 pts regularized #%u at %llu ms "
                       "(displaced stamp, period %d us)\n",
                       g_pts_reg_ch1.regularized, fw_now_ms(),
                       g_pts_reg_ch1.period_us);
        }
        FanoutFrame *fr = &cf->idx[cf->write_seq % FANOUT_FRAMES];
        fr->pos     = start;
        fr->len     = flen;
        fr->mono_us = mono_us;
        fr->rtp_ts  = mono_to_rtp(mono_us, 90000);
        fr->seq     = cf->write_seq;
        fr->is_idr  = is_idr;
        if (sps_len > 0) {
            memcpy(cf->sps_pps, sps_tmp, sps_len);
            cf->sps_pps_len = sps_len;
        }
        cf->write_pos = start + flen;
        cf->write_seq++;
        pthread_mutex_unlock(&cf->lock);
        venc_note_frame(chn, (uint32_t)req.seq_no, ms_ts, 1);
    }

    ioctl(fd, VENC_IOCTL_RELEASE_STREAM, &req);
    return 1;
}

static void *venc_pump_loop(void *arg)
{
    (void)arg;
    /* 12 h soak: ch1 lost single frames only while an SSH login competed for
     * the one core.  See pump_sched.h for why nice and not SCHED_FIFO. */
    int nice_used = 0;
    if (pump_set_nice(PUMP_NICE_WANT, &nice_used) == 0)
        printf("[rtsp] pump thread nice %d\n", nice_used);
    else
        printf("[rtsp] pump thread nice %d failed: %s (continuing)\n",
               nice_used, strerror(errno));

    while (g_pump_running) {
        int got0 = 0, got1 = 0;
        /* Sub first: its frames are small, so draining it costs almost
         * nothing, whereas an IDR copy on ch0 takes several ms and used to sit
         * in front of it. Bounded draining releases up to four finished
         * buffers per channel without a long catch-up run on either one. */
        if (g_sub_active)
            while (got1 < PUMP_DRAIN_MAX &&
                   poll_one_venc(1, g_chn1_fd, g_venc_sub_virt, g_venc_sub_phys,
                                 SUB_VENC_SIZE, MAX_SUB_FRAME))
                got1++;
        while (got0 < PUMP_DRAIN_MAX &&
               poll_one_venc(0, g_chn0_fd, g_venc_virt, g_venc_phys,
                             ENC_VENC_SIZE, MAX_MAIN_FRAME))
            got0++;
        /* Stage 6d: with nobody watching there is no timeline to keep, so the
         * pump idles at 50 Hz instead of spinning at 250 Hz on a device whose
         * free RAM and idle CPU are the scarce resources. */
        if (!got0 && !got1)
            usleep(g_active_clients == 0 ? 20000 : 4000);
    }
    return NULL;
}

int rtsp_pump_start(void)
{
    clock_anchor();
    /* Fresh cadence state for ch1: the process may have restarted while the
     * encoder kept its own sequence numbers. */
    pts_reg_init(&g_pts_reg_ch1);
    /* smolrtsp builds each transport's SSRC with rand(); without a seed the
     * first value is 0 on musl, i.e. a valid but undesirable SSRC 0 that some
     * players treat as "unknown".  Seed once per process. */
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    for (int c = 0; c < 2; c++) {
        pthread_mutex_init(&g_fanout[c].lock, NULL);
        g_fanout[c].write_seq   = 0;
        g_fanout[c].write_pos   = 0;
        g_fanout[c].overruns    = 0;
        g_fanout[c].contig_from = 0;
        g_fanout[c].sps_pps_len = 0;
        memset(g_fanout[c].idx, 0, sizeof(g_fanout[c].idx));
        /* The sub ring is only allocated when the sub encoder is up. */
        g_fanout[c].ring_bytes = (c == 0) ? MAIN_RING_BYTES : SUB_RING_BYTES;
        g_fanout[c].ring = NULL;
        if (c == 1 && !g_sub_active) continue;
        g_fanout[c].ring = malloc(g_fanout[c].ring_bytes);
        if (!g_fanout[c].ring) return -1;
    }
    g_pump_running = 1;
    if (pthread_create(&g_pump_tid, NULL, venc_pump_loop, NULL) != 0) {
        g_pump_running = 0;
        return -1;
    }
    return 0;
}

void rtsp_pump_stop(void)
{
    g_pump_running = 0;
    pthread_join(g_pump_tid, NULL);
    for (int c = 0; c < 2; c++) {
        free(g_fanout[c].ring);
        g_fanout[c].ring = NULL;
    }
}

/* -------------------------------------------------------------------------
 * Client RTSP session
 * ------------------------------------------------------------------------- */
typedef struct {
    int socket_fd;
    struct sockaddr_storage addr;
    socklen_t addr_len;

    uint64_t session_id;
    bool is_playing;
    int  video_chn; /* 0 = main (2304x1296), 1 = sub (640x360) */

    bool is_tcp;
    int rtp_udp_fd;
    int rtcp_udp_fd;

    SmolRTSP_RtpTransport *rtp_transport;
    SmolRTSP_NalTransport *nal_transport;

    audio_codec_t session_audio_codec;
    SmolRTSP_RtpTransport *audio_rtp_transport;
    int audio_rtp_udp_fd;
    int audio_rtcp_udp_fd;
    uint32_t audio_seq;
    uint32_t audio_rtp_ts;
    uint64_t audio_timeline_us;
    uint32_t audio_last_n;
    bool     audio_started;
    uint32_t audio_pkts_sent;
    uint64_t last_audio_mono_us;
    uint32_t last_audio_rtp_ts;

    uint32_t video_seq;
    bool     video_started;  /* video_seq points into the fan-out           */
    bool     wait_idr;       /* fell out of the ring: resume at the next IDR */
    bool     sent_idr;
    uint64_t first_video_mono_us;
    uint64_t last_video_mono_us;
    uint32_t last_video_rtp_ts;
    uint32_t video_pkts_sent;

    /* Per-client TCP coalescer (Audit A F3) and the resumable video frame
     * (Audit A F2): a frame is packetised at most VIDEO_TX_BUDGET bytes per
     * loop iteration, then audio and RTCP get the thread. */
    FullFdWriter fw;
    uint8_t *scratch;        /* allocated on PLAY, sized for the channel (F7) */
    size_t   scratch_cap;
    bool     tx_active;
    size_t   tx_len;
    size_t   tx_off;         /* byte offset of the next unsent NAL */
    size_t   tx_fu_off;      /* payload bytes of that NAL already sent (FU-A) */
    uint32_t tx_ts;
    uint64_t tx_mono_us;
    int      tx_is_idr;
    bool     tx_yielded;     /* last video turn ended because the socket was full */

    /* RTCP channels: >= 0 means the client uses TCP interleaved RTCP. */
    int  video_rtcp_channel;
    int  audio_rtcp_channel;
    bool video_is_tcp;
    bool audio_is_tcp;

    bool     sr_started;
    uint64_t next_sr_ms;
    uint64_t play_start_ms;
} Client;

declImpl(SmolRTSP_Controller, Client);

static void Client_drop(VSelf) {
    VSELF(Client);
    if (self->nal_transport)
        VTABLE(SmolRTSP_NalTransport, SmolRTSP_Droppable).drop(self->nal_transport);
    else if (self->rtp_transport)
        VTABLE(SmolRTSP_RtpTransport, SmolRTSP_Droppable).drop(self->rtp_transport);
    if (self->rtp_udp_fd >= 0) close(self->rtp_udp_fd);
    if (self->rtcp_udp_fd >= 0) close(self->rtcp_udp_fd);

    if (self->audio_rtp_transport)
        VTABLE(SmolRTSP_RtpTransport, SmolRTSP_Droppable).drop(self->audio_rtp_transport);
    if (self->audio_rtp_udp_fd >= 0) close(self->audio_rtp_udp_fd);
    if (self->audio_rtcp_udp_fd >= 0) close(self->audio_rtcp_udp_fd);
}
impl(SmolRTSP_Droppable, Client);

/* Defined with the video path below; PLAY allocates the frame buffer (F7). */
static int ensure_scratch(Client *client, size_t need);

static int select_chn_from_uri(const char *uri)
{
    if ((strstr(uri, "/sub") || strstr(uri, "/stream1") || strstr(uri, "/ch1")) && g_sub_active)
        return 1;
    return 0;
}

static uint8_t audio_pt_for_codec(audio_codec_t c)
{
    if (c == AUDIO_CODEC_PCMU) return 0;
    if (c == AUDIO_CODEC_PCMA) return 8;
    return 97;
}

static int setup_rtp_transport(Client *self, SmolRTSP_Context *ctx, const SmolRTSP_Request *req,
                               uint8_t payload_ty, uint32_t clock_rate,
                               SmolRTSP_RtpTransport **out_transport,
                               int *out_rtp_fd, int *out_rtcp_fd,
                               int *out_rtcp_channel, bool *out_is_tcp)
{
    CharSlice99 transport_val;
    if (!SmolRTSP_HeaderMap_find(&req->header_map, SMOLRTSP_HEADER_TRANSPORT, &transport_val)) {
        smolrtsp_respond(ctx, SMOLRTSP_STATUS_BAD_REQUEST, "Transport not present");
        return -1;
    }

    SmolRTSP_TransportConfig config;
    if (smolrtsp_parse_transport(&config, transport_val) == -1) {
        smolrtsp_respond(ctx, SMOLRTSP_STATUS_BAD_REQUEST, "Malformed Transport");
        return -1;
    }

    if (config.lower == SmolRTSP_LowerTransport_TCP) {
        ifLet(config.interleaved, SmolRTSP_ChannelPair_Some, interleaved) {
            self->is_tcp = true;
            *out_is_tcp = true;
            *out_rtcp_channel = (int)interleaved->rtcp_channel;
            SmolRTSP_Transport t = smolrtsp_transport_tcp(
                SmolRTSP_Context_get_writer(ctx), interleaved->rtp_channel, 0);
            *out_transport = SmolRTSP_RtpTransport_new(t, payload_ty, clock_rate);
            smolrtsp_header(ctx, SMOLRTSP_HEADER_TRANSPORT,
                "RTP/AVP/TCP;unicast;interleaved=%d-%d",
                (int)interleaved->rtp_channel, (int)interleaved->rtcp_channel);
            return 0;
        }
        smolrtsp_respond(ctx, SMOLRTSP_STATUS_BAD_REQUEST, "interleaved not found");
        return -1;
    } else {
        ifLet(config.client_port, SmolRTSP_PortPair_Some, client_port) {
            self->is_tcp = false;
            *out_is_tcp = false;
            *out_rtcp_channel = -1;
            void *ip = smolrtsp_sockaddr_ip((struct sockaddr *)&self->addr);
            *out_rtp_fd = smolrtsp_dgram_socket(self->addr.ss_family, ip, client_port->rtp_port);
            if (*out_rtp_fd < 0) {
                smolrtsp_respond_internal_error(ctx);
                return -1;
            }
            *out_rtcp_fd = smolrtsp_dgram_socket(self->addr.ss_family, ip, client_port->rtcp_port);

            struct sockaddr_storage local_addr;
            socklen_t local_len = sizeof(local_addr);
            uint16_t local_rtp_port = 0, local_rtcp_port = 0;
            if (getsockname(*out_rtp_fd, (struct sockaddr *)&local_addr, &local_len) == 0)
                local_rtp_port = ntohs(((struct sockaddr_in *)&local_addr)->sin_port);
            if (*out_rtcp_fd >= 0 &&
                getsockname(*out_rtcp_fd, (struct sockaddr *)&local_addr, &local_len) == 0)
                local_rtcp_port = ntohs(((struct sockaddr_in *)&local_addr)->sin_port);

            SmolRTSP_Transport t = smolrtsp_transport_udp(*out_rtp_fd);
            *out_transport = SmolRTSP_RtpTransport_new(t, payload_ty, clock_rate);
            smolrtsp_header(ctx, SMOLRTSP_HEADER_TRANSPORT,
                "RTP/AVP/UDP;unicast;client_port=%u-%u;server_port=%u-%u",
                client_port->rtp_port, client_port->rtcp_port,
                local_rtp_port, local_rtcp_port);
            return 0;
        }
        smolrtsp_respond(ctx, SMOLRTSP_STATUS_BAD_REQUEST, "client_port not found");
        return -1;
    }
}

static void Client_options(VSelf, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    VSELF(Client); (void)self; (void)req;
    smolrtsp_header(ctx, SMOLRTSP_HEADER_PUBLIC, "DESCRIBE, SETUP, PLAY, TEARDOWN");
    smolrtsp_respond_ok(ctx);
}

static bool authorize(SmolRTSP_Context *ctx, const SmolRTSP_Request *req)
{
    if (!g_cfg_rtsp_auth) return true;
    CharSlice99 auth = CharSlice99_from_str("");
    const SmolRTSP_HeaderMap *map = &req->header_map;
    for (size_t i = 0; i < map->len; i++) {
        CharSlice99 name = map->headers[i].key;
        if (name.len != 13 || strncasecmp(name.ptr, "Authorization", 13)) continue;
        if (auth.len) goto unauthorized;
        auth = map->headers[i].value;
        if (!auth.len) goto unauthorized;
    }
    if (rtsp_auth_allowed(true, "/etc/shadow", auth.ptr, auth.len)) return true;
unauthorized:
    smolrtsp_header(ctx, SMOLRTSP_HEADER_WWW_AUTHENTICATE, "Basic realm=\"WS03\"");
    smolrtsp_respond(ctx, SMOLRTSP_STATUS_UNAUTHORIZED, "Unauthorized");
    return false;
}

static void Client_describe(VSelf, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    VSELF(Client);
    if (!authorize(ctx, req)) return;
    const char *uri = CharSlice99_alloca_c_str(req->start_line.uri);
    self->video_chn = select_chn_from_uri(uri);
    self->session_audio_codec = audio_get_codec();

    const char *prof_lvl = (self->video_chn == 0) ? "4D0032" : "4D001F";
    char audio_sdp[256] = "";
    if (self->session_audio_codec == AUDIO_CODEC_PCMU) {
        snprintf(audio_sdp, sizeof(audio_sdp),
            "m=audio 0 RTP/AVP 0\r\nc=IN IP4 0.0.0.0\r\na=rtpmap:0 PCMU/%d\r\na=control:streamid=1\r\n",
            AUDIO_SAMPLE_RATE);
    } else if (self->session_audio_codec == AUDIO_CODEC_PCMA) {
        snprintf(audio_sdp, sizeof(audio_sdp),
            "m=audio 0 RTP/AVP 8\r\nc=IN IP4 0.0.0.0\r\na=rtpmap:8 PCMA/%d\r\na=control:streamid=1\r\n",
            AUDIO_SAMPLE_RATE);
    } else if (self->session_audio_codec == AUDIO_CODEC_L16) {
        snprintf(audio_sdp, sizeof(audio_sdp),
            "m=audio 0 RTP/AVP 97\r\nc=IN IP4 0.0.0.0\r\na=rtpmap:97 L16/%d/%d\r\na=control:streamid=1\r\n",
            AUDIO_SAMPLE_RATE, AUDIO_CHANNELS);
    }

    char sdp_buf[768];
    snprintf(sdp_buf, sizeof(sdp_buf),
        "v=0\r\n"
        "o=- %llu %llu IN IP4 0.0.0.0\r\n"
        "s=ak_rtsp_ws03_ch%d\r\n"
        "t=0 0\r\n"
        "m=video 0 RTP/AVP 96\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 packetization-mode=1;profile-level-id=%s\r\n"
        "a=control:streamid=0\r\n"
        "%s",
        (unsigned long long)time(NULL), (unsigned long long)time(NULL),
        self->video_chn, prof_lvl, audio_sdp);

    smolrtsp_header(ctx, SMOLRTSP_HEADER_CONTENT_TYPE, "application/sdp");
    smolrtsp_body(ctx, CharSlice99_from_str(sdp_buf));
    smolrtsp_respond_ok(ctx);
}

static void Client_setup(VSelf, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    VSELF(Client);
    if (!authorize(ctx, req)) return;
    const char *uri = CharSlice99_alloca_c_str(req->start_line.uri);
    bool is_audio = strstr(uri, "streamid=1") != NULL;

    if (is_audio) {
        uint8_t pt = audio_pt_for_codec(self->session_audio_codec);
        if (setup_rtp_transport(self, ctx, req, pt, AUDIO_SAMPLE_RATE,
                                &self->audio_rtp_transport,
                                &self->audio_rtp_udp_fd, &self->audio_rtcp_udp_fd,
                                &self->audio_rtcp_channel, &self->audio_is_tcp) < 0)
            return;
    } else {
        if (!strstr(uri, "streamid=0"))
            self->video_chn = select_chn_from_uri(uri);
        if (setup_rtp_transport(self, ctx, req, 96, 90000,
                                &self->rtp_transport, &self->rtp_udp_fd, &self->rtcp_udp_fd,
                                &self->video_rtcp_channel, &self->video_is_tcp) < 0)
            return;
        self->nal_transport = SmolRTSP_NalTransport_new(self->rtp_transport);
    }

    if (self->session_id == 0) self->session_id = (uint64_t)rand() + 1;
    smolrtsp_header(ctx, SMOLRTSP_HEADER_SESSION, "%llu", (unsigned long long)self->session_id);
    smolrtsp_respond_ok(ctx);
}

static void Client_play(VSelf, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    VSELF(Client);
    if (!authorize(ctx, req)) return;
    self->is_playing    = true;
    self->sent_idr      = false;
    self->video_seq     = 0;
    self->video_started = false;
    self->wait_idr      = false;
    self->tx_active     = false;
    self->tx_off        = 0;
    self->tx_fu_off     = 0;
    self->tx_yielded    = false;
    /* Audit A F7: the frame buffer is allocated here, not in handle_client,
     * and starts small: it grows to the frame size actually needed
     * (stage 6d), so a 640x360 viewer never reserves 640 KB. */
    if (ensure_scratch(self, SCRATCH_INIT) < 0) {
        self->is_playing = false;
        smolrtsp_respond_internal_error(ctx);
        return;
    }
    self->first_video_mono_us = 0;
    self->last_video_mono_us  = 0;
    self->last_video_rtp_ts   = 0;
    self->video_pkts_sent     = 0;
    self->audio_seq      = 0;
    self->audio_rtp_ts   = 0;
    self->audio_timeline_us = 0;
    self->audio_last_n   = 0;
    self->audio_started  = false;
    self->audio_pkts_sent = 0;
    self->last_audio_mono_us = 0;
    self->last_audio_rtp_ts  = 0;
    self->sr_started  = false;
    self->next_sr_ms  = 0;
    self->play_start_ms = mono_now_us() / 1000ull;
    smolrtsp_header(ctx, SMOLRTSP_HEADER_RANGE, "npt=now-");
    smolrtsp_respond_ok(ctx);
}

static void Client_teardown(VSelf, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    VSELF(Client); (void)req;
    self->is_playing = false;
    self->tx_active  = false;
    /* Release the frame buffer at TEARDOWN, not only when the socket closes:
     * a player that stops PLAYing must not keep up to 640 KB of a 64 MB device
     * (stage 6d - the buffer is now grown on demand, so this is real memory). */
    free(self->scratch);
    self->scratch     = NULL;
    self->scratch_cap = 0;
    smolrtsp_respond_ok(ctx);
}

static void Client_unknown(VSelf, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    VSELF(Client); (void)self; (void)req;
    smolrtsp_respond(ctx, SMOLRTSP_STATUS_METHOD_NOT_ALLOWED, "Method Not Allowed");
}

static SmolRTSP_ControlFlow Client_before(VSelf, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    VSELF(Client); (void)self; (void)ctx; (void)req;
    return SmolRTSP_ControlFlow_Continue;
}

static void Client_after(VSelf, ssize_t ret, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    VSELF(Client); (void)self; (void)ctx; (void)req; (void)ret;
}

impl(SmolRTSP_Controller, Client);

/* -------------------------------------------------------------------------
 * Video packetisation: whole access unit, budgeted per loop iteration.
 * ------------------------------------------------------------------------- */
#define MAX_FRAME_NALS   64
#define VIDEO_TX_BUDGET  24576   /* ~24 KB of H.264 per client-loop turn */
/* One interleaved RTP packet: 4 ($ ch len) + 12 (RTP) + 2 (FU) + 1198. */
#define VIDEO_PKT_ROOM   (4 + 12 + SMOLRTSP_MAX_H264_NALU_SIZE)

/* Budgeted mode only: true when the coalescer cannot take one more whole
 * packet right now.  Two gates, in this order (stage 6d):
 *  1. TIOCOUTQ (`--tx-outq-cap`, off by default, see main.c): bytes queued in
 *     the kernel - including sent but unacknowledged ones - plus bytes still
 *     in the coalescer.  Above the cap there is no point pushing another
 *     packet - the kernel queue is what the receiver has not seen yet, and
 *     audio is due every 32 ms whatever the video backlog is.
 *  2. Coalescer room: one non-blocking push (no poll()), and yield if the
 *     packet still does not fit.
 * The caller then ends the turn, so audio and RTCP run while the socket
 * drains instead of queueing behind the rest of a 300 KB single-slice IDR. */
static int video_must_yield(Client *client, int *err)
{
    FullFdWriter *fw = &client->fw;
    if (g_cfg_tx_outq_cap > 0) {
        int outq = 0;
        if (ioctl(client->socket_fd, TIOCOUTQ, &outq) == 0 &&
            outq + (int)fw->used >= g_cfg_tx_outq_cap) {
            if (fw_flush_nb(fw) < 0) *err = 1;
            client->tx_yielded = true;
            return 1;
        }
    }
    if (sizeof fw->buf - fw->used >= VIDEO_PKT_ROOM) return 0;
    if (fw_flush_nb(fw) < 0) { *err = 1; client->tx_yielded = true; return 1; }
    if (sizeof fw->buf - fw->used < VIDEO_PKT_ROOM) {
        client->tx_yielded = true;
        return 1;
    }
    return 0;
}

/* Send the NALs of data[0..len).
 *
 * budget == 0: send everything (the late-joiner SPS/PPS header).
 * budget  > 0: stop once `budget` bytes went to the transport, or as soon as
 *   the TCP socket stops taking bytes - at RTP-packet granularity, also in
 *   the middle of a NAL.  This encoder emits ONE slice per frame by default
 *   (numSlices 1, REPORT_BATCH1 §3; --slices N is the untested live lever
 *   that would change it), so a 300 KB IDR is a single NAL and a
 *   between-NAL budget alone held the thread for the whole IDR (330 ms audio
 *   holes).  *fu_off carries the payload bytes of a fragmented NAL already
 *   sent; *consumed is the byte offset of the first NAL not finished.
 *
 * FU-A is cut exactly like smolrtsp's send_fragmentized_nal_data (chunks of
 * SMOLRTSP_MAX_H264_NALU_SIZE - 2, S on the first, E on the last), so the
 * wire format is unchanged.  Audit A F5: the RTP marker goes on the last
 * packet of the last VCL NAL of the access unit only. */
static int send_nal_list(Client *client, const uint8_t *data, size_t len,
                         uint32_t ts, size_t budget, size_t *consumed,
                         size_t *fu_off)
{
    NalRef nals[MAX_FRAME_NALS];
    int cnt = nal_split(data, len, nals, MAX_FRAME_NALS);
    if (cnt <= 0) {
        if (consumed) *consumed = len;
        if (fu_off) *fu_off = 0;
        return 0;
    }

    /* The marker is only known once the end of the access unit is in view. */
    size_t last_end = (size_t)nals[cnt - 1].off + nals[cnt - 1].len;
    int complete = (last_end >= len);
    int last_vcl = -1;
    if (complete) {
        for (int i = 0; i < cnt; i++)
            if (nals[i].type >= 1 && nals[i].type <= 5) last_vcl = i;
    }

    const int tcp = client->video_is_tcp && g_cfg_tx_nal_yield;
    size_t sent = 0, done = 0;           /* done = end of the last whole NAL */
    size_t foff = fu_off ? *fu_off : 0;  /* applies to nals[0] only          */
    int err = 0;
    for (int i = 0; i < cnt; i++) {
        const uint8_t *nal = data + nals[i].off;
        if (nals[i].len == 0) { done = (size_t)nals[i].off; continue; }
        SmolRTSP_H264NalHeader h264_hdr = SmolRTSP_H264NalHeader_parse(nal[0]);
        SmolRTSP_NalHeader hdr = SmolRTSP_NalHeader_H264(h264_hdr);
        const bool au_end = (i == last_vcl);

        if (nals[i].len <= SMOLRTSP_MAX_H264_NALU_SIZE || !budget || !g_cfg_tx_nal_yield) {
            if (budget && tcp && video_must_yield(client, &err)) goto yield;
            SmolRTSP_NalUnit nalu = {
                .header  = hdr,
                .payload = U8Slice99_new((uint8_t *)(nal + 1), nals[i].len - 1),
            };
            errno = 0;
            if (SmolRTSP_NalTransport_send_packet(
                    client->nal_transport, SmolRTSP_RtpTimestamp_Raw(ts),
                    au_end, nalu) == -1)
                return -1;
            sent += nals[i].len;
        } else {
            const uint8_t *pl = nal + 1;
            const size_t plen  = nals[i].len - 1;
            const size_t chunk = SMOLRTSP_MAX_H264_NALU_SIZE -
                                 SmolRTSP_NalHeader_fu_size(hdr);
            uint8_t fuh[4];
            while (foff < plen) {
                if ((sent >= budget) || (tcp && video_must_yield(client, &err)))
                    goto yield;
                size_t n = plen - foff < chunk ? plen - foff : chunk;
                const bool first = (foff == 0), last = (foff + n == plen);
                SmolRTSP_NalHeader_write_fu_header(hdr, fuh, first, last);
                errno = 0;
                if (SmolRTSP_RtpTransport_send_packet(
                        client->rtp_transport, SmolRTSP_RtpTimestamp_Raw(ts),
                        last && au_end,
                        U8Slice99_new(fuh, SmolRTSP_NalHeader_fu_size(hdr)),
                        U8Slice99_new((uint8_t *)(pl + foff), n)) == -1)
                    return -1;
                foff += n;
                sent += n;
            }
            foff = 0;
        }
        done = (size_t)nals[i].off + nals[i].len;
        if (budget && sent >= budget && i + 1 < cnt) break;
    }
    if (consumed) *consumed = done > len ? len : done;
    if (fu_off) *fu_off = 0;
    if (consumed && done == 0) *consumed = len;   /* nothing sendable */
    return 0;

yield:
    if (err) return -1;
    /* Resume at the NAL in flight: the next nal_split() from `done` finds it
     * as nals[0], and fu_off says how much of its payload already left. */
    if (consumed) *consumed = done;
    if (fu_off) *fu_off = foff;
    return 0;
}

/* Audit A F7 + stage 6d: the per-client frame buffer exists only once the
 * client plays and starts at SCRATCH_INIT, growing in SCRATCH_STEP steps to the
 * frame actually being fetched.  `need` is the exact byte count required now;
 * the channel maximum is the hard ceiling. */
static int ensure_scratch(Client *client, size_t need)
{
    size_t max = (client->video_chn == 0) ? MAX_MAIN_FRAME : MAX_SUB_FRAME;
    if (need < SCRATCH_INIT) need = SCRATCH_INIT;
    if (need > max) return -1;          /* cannot serve a frame this large    */
    if (client->scratch && client->scratch_cap >= need) return 0;

    size_t want = (need + SCRATCH_STEP - 1) / SCRATCH_STEP * SCRATCH_STEP;
    if (want > max) want = max;

    uint8_t *p = realloc(client->scratch, want);
    if (!p) return -1;
    client->scratch = p;
    client->scratch_cap = want;
    return 0;
}

/* Frame `s` is still readable: written, inside the index window, its index
 * entry not reused, and its bytes not yet overwritten in the byte ring.
 * Caller holds cf->lock; w is cf->write_seq. */
static int fanout_frame_valid(const ChannelFanout *cf, uint32_t s, uint32_t w)
{
    if (s >= w || w - s > FANOUT_FRAMES || !cf->ring) return 0;
    const FanoutFrame *fr = &cf->idx[s % FANOUT_FRAMES];
    if (fr->seq != s) return 0;
    return cf->write_pos - fr->pos <= cf->ring_bytes;
}

/* Copy the next frame for this client out of the fan-out ring and arm the
 * resumable sender.  Returns 1 armed, 0 nothing to send, -1 error. */
static int video_fetch(Client *client)
{
    ChannelFanout *cf = &g_fanout[client->video_chn];

    size_t   flen = 0, hdr_len = 0;
    uint32_t rtp_ts = 0;
    uint64_t frame_mono_us = 0;
    int      is_idr = 0;
    int      want_idr = 0;      /* g_cfg_idr_on_play: ask the encoder for one */
    uint8_t  hdr[256];

    pthread_mutex_lock(&cf->lock);
    uint32_t w = cf->write_seq;
    uint32_t earliest = (w > FANOUT_FRAMES) ? (w - FANOUT_FRAMES) : 0;
    if (!client->video_started && w > 0) {
        /* Start at the newest IDR still held, so a new viewer decodes at once;
         * if none is held (or it is too old for the audio ring), start at the
         * next one. */
        uint64_t now_us = mono_now_us();
        client->video_seq = w;
        client->wait_idr  = true;
        for (uint32_t s = w; s > earliest; s--) {
            if (fanout_frame_valid(cf, s - 1, w) && cf->idx[(s - 1) % FANOUT_FRAMES].is_idr) {
                const FanoutFrame *idr = &cf->idx[(s - 1) % FANOUT_FRAMES];
                /* The per-channel encoder clock is anchored to mono_now_us()
                 * at the first copied frame, so a fresh frame's stamp can be
                 * slightly AHEAD of now.  Unsigned subtraction would wrap that
                 * to a huge age and refuse a perfectly fresh IDR; treat a
                 * future stamp as age 0. */
                int64_t idr_age_us = (int64_t)(now_us - idr->mono_us);
                if (idr_age_us < 0) idr_age_us = 0;
                if (idr_age_us <= (int64_t)STARTUP_IDR_MAX_AGE_US &&
                    (int32_t)((s - 1) - cf->contig_from) >= 0) {
                    client->video_seq = s - 1;
                    client->wait_idr  = false;
                }
                break;  /* newest IDR: use it or wait for the next */
            }
        }
        /* No usable IDR held (none yet, or older than the audio ring can
         * bridge): ask the encoder for one instead of waiting out the GOP. */
        if (client->wait_idr) want_idr = 1;
        client->video_started = true;
    }
    while (client->video_started && client->video_seq < w) {
        uint32_t s = client->video_seq;
        if (!fanout_frame_valid(cf, s, w)) {
            /* Behind by more than the ring holds: the frames this client still
             * needs are gone. Resume at an IDR so the decoder never sees a
             * P-frame whose reference was dropped. */
            cf->overruns++;
            if (cf->overruns <= 5 || cf->overruns % 100 == 0)
                printf("[rtsp] ch%d viewer fell behind the %d-frame buffer (lag %u), "
                       "resuming at the next IDR (overruns %u)\n",
                       client->video_chn, FANOUT_FRAMES, w - s, cf->overruns);
            uint32_t n = earliest;
            while (n < w && !fanout_frame_valid(cf, n, w)) n++;
            client->video_seq = n;
            client->wait_idr  = true;
            want_idr = 1;   /* stage 6c: don't make the viewer wait a whole GOP */
            continue;
        }
        const FanoutFrame *fr = &cf->idx[s % FANOUT_FRAMES];
        if (client->wait_idr && !fr->is_idr) {
            client->video_seq++;
            continue;
        }
        client->wait_idr = false;
        if (fr->len <= client->scratch_cap ||
            (ensure_scratch(client, fr->len) == 0 && fr->len <= client->scratch_cap)) {
            flen   = fr->len;
            rtp_ts = fr->rtp_ts;
            frame_mono_us = fr->mono_us;
            is_idr = fr->is_idr;
            memcpy(client->scratch, cf->ring + (uint32_t)(fr->pos % cf->ring_bytes), flen);
            if (!client->sent_idr && !is_idr && cf->sps_pps_len > 0) {
                hdr_len = cf->sps_pps_len;
                memcpy(hdr, cf->sps_pps, hdr_len);
            }
        }
        client->video_seq++;
        break;
    }
    pthread_mutex_unlock(&cf->lock);

    /* Outside the fan-out lock: an ioctl that may sleep has no business
     * holding up the encoder pump. */
    if (want_idr && g_cfg_idr_on_play)
        (void)venc_request_idr(client->video_chn);

    if (flen == 0) return 0;

    if (is_idr) {
        if (!client->sent_idr && client->first_video_mono_us == 0)
            client->first_video_mono_us = frame_mono_us;
        client->sent_idr = true;
    }
    if (!client->sent_idr && hdr_len > 0) {
        /* Late joiner mid-GOP: hand it the cached parameter sets first, as
         * their own little access unit (no VCL NAL, so no marker bit). */
        size_t used = 0;
        if (client->first_video_mono_us == 0)
            client->first_video_mono_us = frame_mono_us;
        if (send_nal_list(client, hdr, hdr_len, rtp_ts, 0, &used, NULL) < 0) return -1;
        client->sent_idr = true;
    }

    client->tx_active = true;
    client->tx_len    = flen;
    client->tx_off    = 0;
    client->tx_fu_off = 0;
    client->tx_ts     = rtp_ts;
    client->tx_mono_us = frame_mono_us;
    client->tx_is_idr  = is_idr;
    return 1;
}

/* Send at most VIDEO_TX_BUDGET bytes of the frame in flight, fewer when the
 * TCP socket is full (the turn then ends and audio/RTCP get the thread). */
static int video_tx_run(Client *client)
{
    size_t used = 0;
    if (send_nal_list(client, client->scratch + client->tx_off,
                      client->tx_len - client->tx_off, client->tx_ts,
                      VIDEO_TX_BUDGET, &used, &client->tx_fu_off) < 0)
        return -1;
    client->tx_off += used;
    if (client->tx_off >= client->tx_len && client->tx_fu_off == 0) {
        client->tx_active = false;
        /* End of an access unit: release the tail now (Nagle would hold the
         * sub-MSS remainder until the next ACK).  Non-blocking (stage 6d): the
         * remainder stays in the coalescer and the next turn or the idle wait
         * in handle_client() drains it, so a slow viewer never parks this
         * thread for FWRITER_POLL_MS per 16 KB. */
        if (fw_flush_nb(&client->fw) < 0) return -1;
        client->last_video_mono_us = client->tx_mono_us;
        client->last_video_rtp_ts  = client->tx_ts;
        client->video_pkts_sent++;
    }
    return 0;
}

static int send_next_video_frame(Client *client)
{
    if (!client->nal_transport) return 0;
    client->tx_yielded = false;
    if (!client->tx_active) {
        if (ensure_scratch(client, SCRATCH_INIT) < 0) return -1;
        int got = video_fetch(client);
        if (got < 0) return -1;
        if (got == 0) return 0;
    }
    return video_tx_run(client) < 0 ? -1 : 1;
}

static int send_next_audio_frame(Client *client)
{
    if (!client->audio_rtp_transport || client->session_audio_codec == AUDIO_CODEC_OFF)
        return 0;

    /* A/V alignment: audio must not lead the video.  Wait until the client has
     * its first video frame (an IDR), then start at the audio period captured
     * closest to that frame's CLOCK_MONOTONIC instant.  Before this, audio
     * started at ring slot w-2 while video waited for an IDR, i.e. up to two
     * seconds out of phase. */
    if (!client->sent_idr) return 0;
    if (!client->audio_started) {
        uint64_t target = client->first_video_mono_us;
        uint32_t seq = 0;
        uint32_t w = audio_write_seq();
        uint64_t newest = 0;
        if (target == 0) target = mono_now_us();
        /* If the capture thread has not yet produced the period covering the
         * first video frame, wait: starting at an older period made audio
         * lead by 2-3 periods whenever the player thread was scheduled late. */
        if (w == 0 || !audio_slot_mono_us(w - 1, &newest) ||
            newest + (uint64_t)AUDIO_PERIOD_SAMPLES * 1000000ull /
                     AUDIO_SAMPLE_RATE < target)
            return 0;
        if (audio_find_seq_near(target, &seq))
            client->audio_seq = seq;
        client->audio_started = true;
    }

    int16_t pcm[AUDIO_PERIOD_SAMPLES];
    size_t n_samples = 0;
    int got = audio_read_seq(&client->audio_seq, pcm, AUDIO_PERIOD_SAMPLES, &n_samples);
    if (got <= 0) return 0;

    /* The slot actually read (audio_read_seq may have skipped wrapped slots). */
    uint64_t slot_mono_us = 0;
    if (!audio_slot_mono_us(client->audio_seq - 1, &slot_mono_us))
        slot_mono_us = mono_now_us();

    /* Sample-counter timeline: it advances by exactly n_samples, so capture
     * jitter never reaches the RTP timestamps.  A real gap (a ring drop or a
     * device overrun) shows up as a large difference from the slot's capture
     * stamp and resyncs once; ordinary 1-2 period jitter does not. */
    if (client->audio_pkts_sent == 0) {
        client->audio_timeline_us = slot_mono_us;
    } else {
        uint64_t expected = client->audio_timeline_us +
            (uint64_t)client->audio_last_n * 1000000ull / AUDIO_SAMPLE_RATE;
        int64_t d = (int64_t)slot_mono_us - (int64_t)expected;
        if (d > 80000 || d < -80000)
            client->audio_timeline_us = slot_mono_us;
        else
            client->audio_timeline_us = expected;
    }

    uint32_t ts = mono_to_rtp(client->audio_timeline_us, AUDIO_SAMPLE_RATE);

    uint8_t wire[AUDIO_PERIOD_SAMPLES * 2];
    size_t wire_len = 0;
    if (client->session_audio_codec == AUDIO_CODEC_PCMU) {
        g711_encode(0, pcm, wire, n_samples);
        wire_len = n_samples;
    } else if (client->session_audio_codec == AUDIO_CODEC_PCMA) {
        g711_encode(1, pcm, wire, n_samples);
        wire_len = n_samples;
    } else {
        uint16_t *net = (uint16_t *)wire;
        for (size_t i = 0; i < n_samples; i++)
            net[i] = htons((uint16_t)pcm[i]);
        wire_len = n_samples * 2;
    }

    U8Slice99 payload = U8Slice99_new(wire, wire_len);
    if (SmolRTSP_RtpTransport_send_packet(
            client->audio_rtp_transport, SmolRTSP_RtpTimestamp_Raw(ts),
            true, U8Slice99_empty(), payload) == -1)
        return -1;
    /* An audio period is due every 32 ms: never leave it behind video bytes
     * that are still in the coalescer (Audit A F3).  Non-blocking since stage
     * 6d - whatever the socket does not take now stays queued for the next
     * turn instead of parking this thread in poll(). */
    if (fw_flush_nb(&client->fw) < 0) return -1;

    client->audio_rtp_ts    = ts;
    client->audio_last_n    = (uint32_t)n_samples;
    client->last_audio_mono_us = client->audio_timeline_us;
    client->last_audio_rtp_ts  = ts;
    client->audio_pkts_sent++;
    return 1;
}

#define RTCP_SR_INTERVAL_MS 2000

/* Full write on the non-blocking RTSP TCP socket (same policy as FullFdWriter). */
static int write_all_fd(int fd, const void *data, size_t len)
{
    const uint8_t *p = data;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n > 0) { done += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pw = { .fd = fd, .events = POLLOUT };
            if (poll(&pw, 1, 2000) > 0) continue;
        }
        return -1;
    }
    return 0;
}

/* One SR carrying the exact (NTP, RTP) pair of the last packet sent, so the
 * receiver maps RTP ticks to wall time with no guess.  Delivered as an
 * interleaved `$ <ch> <len>` frame on TCP and as a datagram on UDP. */
static int send_one_rtcp_sr(Client *client, int is_audio,
                            uint32_t ntp_sec, uint32_t ntp_frac,
                            uint32_t rtp_ts, uint32_t pkt_count,
                            uint32_t octet_count, uint32_t ssrc)
{
    SmolRTSP_RtcpSr sr = {
        .padding     = false,
        .rc          = 0,
        .ssrc        = htonl(ssrc),   /* RTP writes htonl(ssrc); SR must match */
        .ntp_sec     = htonl(ntp_sec),
        .ntp_frac    = htonl(ntp_frac),
        .rtp_ts      = htonl(rtp_ts),
        .pkt_count   = htonl(pkt_count),
        .octet_count = htonl(octet_count),
    };
    uint8_t buf[SMOLRTSP_RTCP_SR_SIZE_BASE];
    uint8_t *end = SmolRTSP_RtcpSr_serialize(sr, buf);
    (void)end;

    if (is_audio ? client->audio_is_tcp : client->video_is_tcp) {
        int ch = is_audio ? client->audio_rtcp_channel : client->video_rtcp_channel;
        if (ch < 0) return 0;
        /* Audit A F6: one 32-byte interleaved frame, written atomically.
         * The old code wrote the 4-byte `$ <ch> <len>` header and the 28-byte
         * SR separately and ignored failures, so a timeout between the two
         * left the client's parser permanently one frame out of step.
         * 32 bytes is far below any socket-buffer floor: a single write()
         * either takes all of it or returns EAGAIN with nothing queued. */
        uint8_t frame[4 + SMOLRTSP_RTCP_SR_SIZE_BASE];
        frame[0] = 0x24;
        frame[1] = (uint8_t)ch;
        frame[2] = (uint8_t)(sizeof(buf) >> 8);
        frame[3] = (uint8_t)(sizeof(buf) & 0xff);
        memcpy(frame + 4, buf, sizeof(buf));
        /* Stage 6d: only send the SR when the interleaved stream is empty.
         * fw_flush_nb() cannot block, so a backed-up socket skips this SR (the
         * next one is 2 s away) instead of stalling video and audio behind it. */
        int fr = fw_flush_nb(&client->fw);
        if (fr < 0) return -1;
        if (fr > 0) return 0;
        /* ov8 soak audit N1: a non-blocking TCP write may accept PART of these
         * 32 bytes (the unsent-tail skb has room, the next one is refused by
         * TCP_NOTSENT_LOWAT). The old code wrote the frame directly and
         * returned -1 on a short count, which the caller discarded - leaving a
         * truncated `$ <ch> <len>` frame that desynchronised the client's
         * interleaved parser for the rest of the session. The coalescer is
         * empty here (fr == 0), so queue the whole frame through it:
         * fw_flush_nb() writes what the socket takes and keeps the tail in
         * order, and every later RTP/RTSP byte drains after it. A partial
         * write is therefore normal, not an error. */
        memcpy(client->fw.buf, frame, sizeof(frame));
        client->fw.used = sizeof(frame);
        if (fw_flush_nb(&client->fw) < 0) return -1;
        return 0;
    }

    int fd = is_audio ? client->audio_rtcp_udp_fd : client->rtcp_udp_fd;
    if (fd < 0) return 0;
    return write_all_fd(fd, buf, sizeof(buf));
}

static int send_rtcp_reports(Client *client)
{
    if (!client->sent_idr || client->video_pkts_sent == 0) return 0;
    if (client->last_video_mono_us == 0) return 0;

    int audio_on = (client->audio_rtp_transport &&
                    client->session_audio_codec != AUDIO_CODEC_OFF);
    uint64_t now_ms = mono_now_us() / 1000ull;
    /* Normally wait for the first audio period so both SRs go out together.
     * If audio capture is broken, still give the player a video SR. */
    if (audio_on && client->audio_pkts_sent == 0 &&
        now_ms - client->play_start_ms < 500)
        return 0;

    if (client->sr_started && now_ms < client->next_sr_ms) return 0;
    client->sr_started = true;
    client->next_sr_ms = now_ms + RTCP_SR_INTERVAL_MS;

    if (client->play_start_ms != 0 && now_ms - client->play_start_ms < 1000) {
        printf("[rtsp] initial RTCP SR sent (video%s) %.0f ms after PLAY\n",
               audio_on ? "+audio" : "", (double)(now_ms - client->play_start_ms));
        fflush(stdout);
    }

    /* ov8 soak audit N1: report a fatal SR write. The caller closes the
     * client with reason "rtcp_sr" instead of streaming on past a session
     * whose control channel is gone. */
    uint32_t sec, frac;
    mono_to_ntp(client->last_video_mono_us, &sec, &frac);
    if (send_one_rtcp_sr(client, 0, sec, frac, client->last_video_rtp_ts,
                         SmolRTSP_RtpTransport_pkt_count(client->rtp_transport),
                         SmolRTSP_RtpTransport_octet_count(client->rtp_transport),
                         SmolRTSP_RtpTransport_ssrc(client->rtp_transport)) < 0)
        return -1;

    if (audio_on && client->last_audio_mono_us != 0) {
        mono_to_ntp(client->last_audio_mono_us, &sec, &frac);
        if (send_one_rtcp_sr(client, 1, sec, frac, client->last_audio_rtp_ts,
                             SmolRTSP_RtpTransport_pkt_count(client->audio_rtp_transport),
                             SmolRTSP_RtpTransport_octet_count(client->audio_rtp_transport),
                             SmolRTSP_RtpTransport_ssrc(client->audio_rtp_transport)) < 0)
            return -1;
    }
    return 0;
}

/* One line per closed PLAY session (ov8 soak audit §3.3): which branch ended
 * the client, errno, how long the coalescer went without the socket accepting
 * a byte, how much was still queued in userspace, and what the kernel still
 * held (TIOCOUTQ). Without this a 4 s stall and a peer FIN look identical in
 * the log. Best-effort TIOCOUTQ: an fd that is already gone reports -1. */
static void log_client_close(const Client *client, const char *reason, int err)
{
    int outq = -1;
    if (client->socket_fd >= 0) {
        int v = 0;
        if (ioctl(client->socket_fd, TIOCOUTQ, &v) == 0) outq = v;
    }
    uint64_t now = fw_now_ms();
    long long stall_ms = 0;
    if (now >= client->fw.last_progress_ms)
        stall_ms = (long long)(now - client->fw.last_progress_ms);
    printf("[rtsp] close at %llu ms ch=%s reason=%s errno=%d stall_ms=%lld "
           "fw_used=%zu tiocoutq=%d\n",
           (unsigned long long)now, client->video_chn == 0 ? "main" : "sub",
           reason, err, stall_ms, client->fw.used, outq);
    fflush(stdout);
}

void handle_client(int client_fd, struct sockaddr_storage *client_addr, socklen_t addr_len)
{
    int flags = fcntl(client_fd, F_GETFL, 0);
    fcntl(client_fd, F_SETFL, flags | O_NONBLOCK);

    /* Audit A F3: without TCP_NODELAY the sub-MSS tail of every frame waits
     * for the previous ACK (5-40 ms on a busy 2.4 GHz link, 30 times a
     * second); with it alone every 1216-byte write becomes its own segment,
     * so it is paired with the 16 KB coalescer in FullFdWriter.  The send
     * buffer (64 KB) and the unsent low-water mark (16 KB) bound how much of
     * a ~300 KB single-slice IDR can sit in the socket ahead of the next
     * audio packet; the intra-NAL yield in send_nal_list() then hands the
     * thread to audio/RTCP whenever the socket stops taking bytes. */
    int one = 1;
    setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    int sndbuf = g_cfg_sndbuf;
    setsockopt(client_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
    /* TCP_NOTSENT_LOWAT bounds the bytes queued but not yet sent: a
     * non-blocking write returns EAGAIN once that many are waiting, so the
     * intra-NAL yield hands the thread to audio before a whole IDR piles up
     * in the socket ahead of the next audio packet. */
    if (g_cfg_notsent_lowat > 0) {
        int lowat = g_cfg_notsent_lowat;
        setsockopt(client_fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, sizeof lowat);
    }

    Client client;
    memset(&client, 0, sizeof(client));
    clock_anchor();
    client.socket_fd         = client_fd;
    memcpy(&client.addr, client_addr, addr_len);
    client.addr_len          = addr_len;
    client.rtp_udp_fd        = -1;
    client.rtcp_udp_fd       = -1;
    client.audio_rtp_udp_fd  = -1;
    client.audio_rtcp_udp_fd = -1;
    client.video_rtcp_channel = -1;
    client.audio_rtcp_channel = -1;
    fw_init(&client.fw, client_fd);

    SmolRTSP_Controller controller = DYN(Client, SmolRTSP_Controller, &client);
    SmolRTSP_Writer writer = DYN(FullFdWriter, SmolRTSP_Writer, &client.fw);

    char buf[4096];
    size_t buf_len = 0;

    /* ov8 soak audit: one concise line per closed PLAY session, so a future
     * soak can attribute a disconnect to a branch instead of a timestamp. */
    const char *close_reason = "peer_eof";
    int         close_errno  = 0;
    bool        had_play     = false;

    while (client_fd >= 0) {
        struct pollfd pfd = { .fd = client_fd, .events = POLLIN };
        int poll_ret = poll(&pfd, 1, client.is_playing ? 0 : 5000);
        if (poll_ret < 0) {
            if (errno == EINTR) continue;
            close_reason = "poll_err";
            close_errno  = errno;
            break;
        }
        if (poll_ret > 0) {
            ssize_t n = recv(client_fd, buf + buf_len, sizeof(buf) - buf_len - 1, 0);
            if (n < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    close_reason = "read_err";
                    close_errno  = errno;
                    break;
                }
            } else if (n == 0) {
                close_reason = "peer_eof";
                break;
            } else {
                buf_len += (size_t)n;
                buf[buf_len] = '\0';

                /* Strip interleaved RTCP packets ($ <ch> <len_hi> <len_lo> ...) before RTSP parser */
                while (buf_len > 0 && (uint8_t)buf[0] == 0x24) {
                    if (buf_len < 4) break;
                    size_t pkt_len = 4 + (((size_t)(uint8_t)buf[2] << 8) | (uint8_t)buf[3]);
                    if (buf_len < pkt_len) break;
                    memmove(buf, buf + pkt_len, buf_len - pkt_len);
                    buf_len -= pkt_len;
                }

                if (buf_len > 0 && (uint8_t)buf[0] != 0x24) {
                    SmolRTSP_Request req = SmolRTSP_Request_uninit();
                    CharSlice99 input = CharSlice99_new(buf, buf_len);
                    SmolRTSP_ParseResult res = SmolRTSP_Request_parse(&req, input);
                    bool should_consume = false;
                    size_t bytes_to_consume = 0;

                    match(res) {
                        of(SmolRTSP_ParseResult_Success, status) {
                            match(*status) {
                                of(SmolRTSP_ParseStatus_Complete, offset) {
                                    should_consume = true;
                                    bytes_to_consume = *offset;
                                }
                                otherwise {}
                            }
                        }
                        of(SmolRTSP_ParseResult_Failure, err) {
                            (void)err;
                            buf_len = 0;
                        }
                    }

                    if (should_consume) {
                        bool was_teardown = CharSlice99_primitive_eq(
                            req.start_line.method, CharSlice99_from_str("TEARDOWN"));
                        smolrtsp_dispatch(writer, controller, &req);
                        /* smolrtsp serialises the reply through write(),
                         * i.e. into the coalescer: push it now, or a client
                         * that is not yet playing waits for it forever
                         * (seen live 2026-11-29: OPTIONS never answered). */
                        if (fw_flush_all(&client.fw) < 0) {
                            close_reason = "reply_flush";
                            close_errno  = errno;
                            break;
                        }
                        if (bytes_to_consume < buf_len) {
                            memmove(buf, buf + bytes_to_consume, buf_len - bytes_to_consume);
                            buf_len -= bytes_to_consume;
                        } else {
                            buf_len = 0;
                        }
                        if (was_teardown) { close_reason = "teardown"; break; }
                    }
                }
            }
        }

        if (client.is_playing) {
            had_play = true;
            /* Audit A F2: at most ~24 KB of video per turn, then audio and
             * RTCP are serviced before the next slice.  Nothing here sleeps
             * while a frame is in flight. */
            int vr = send_next_video_frame(&client);
            int ar = send_next_audio_frame(&client);
            if (vr < 0 || ar < 0) {
                close_reason = "media_send";
                close_errno  = errno;
                break;
            }
            if (send_rtcp_reports(&client) < 0) {
                close_reason = "rtcp_sr";
                close_errno  = errno;
                break;
            }
            /* Stage 6d: push whatever the coalescer still holds, without
             * waiting for the socket. */
            if (client.fw.used > 0 && fw_flush_nb(&client.fw) < 0) {
                close_reason = "media_send";
                close_errno  = errno;
                break;
            }
            /* Idle turn: nothing new to send or the video path yielded on a
             * full socket.  Wait briefly for the socket to drain or for the
             * next request instead of a 1 ms busy spin. */
            if (ar == 0 && (vr == 0 || client.tx_yielded)) {
                struct pollfd wp = {
                    .fd     = client_fd,
                    .events = POLLIN | (client.fw.used > 0 ? POLLOUT : 0),
                };
                int wpr = poll(&wp, 1, 4);
                if (wpr < 0 && errno != EINTR) {
                    close_reason = "poll_err";
                    close_errno  = errno;
                    break;
                }
            }
        }
    }

    if (had_play)
        log_client_close(&client, close_reason, close_errno);

    (void)fw_flush_all(&client.fw);
    free(client.scratch);
    VCALL(DYN(Client, SmolRTSP_Droppable, &client), drop);
    close(client_fd);
}

struct client_arg {
    int fd;
    struct sockaddr_storage addr;
    socklen_t len;
};

static void *client_thread_entry(void *p)
{
    struct client_arg *ca = (struct client_arg *)p;
    handle_client(ca->fd, &ca->addr, ca->len);
    free(ca);
    __sync_fetch_and_sub(&g_active_clients, 1);
    return NULL;
}

void spawn_client_thread(int client_fd, struct sockaddr_storage *client_addr, socklen_t addr_len)
{
    if (__sync_fetch_and_add(&g_active_clients, 1) >= MAX_CLIENTS) {
        __sync_fetch_and_sub(&g_active_clients, 1);
        close(client_fd);
        return;
    }
    struct client_arg *ca = malloc(sizeof(*ca));
    if (!ca) {
        __sync_fetch_and_sub(&g_active_clients, 1);
        close(client_fd);
        return;
    }
    ca->fd  = client_fd;
    ca->addr = *client_addr;
    ca->len = addr_len;

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 262144);
    if (pthread_create(&tid, &attr, client_thread_entry, ca) != 0) {
        free(ca);
        __sync_fetch_and_sub(&g_active_clients, 1);
        close(client_fd);
    }
    pthread_attr_destroy(&attr);
}
