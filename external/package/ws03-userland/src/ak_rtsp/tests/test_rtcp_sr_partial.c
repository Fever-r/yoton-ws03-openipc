/* Host unit test (ov8 soak audit N1): a 32-byte RTCP Sender Report must reach
 * the TCP socket as one intact interleaved `$ <ch> <len>` frame even when the
 * kernel accepts only PART of the write.
 *
 * Before the fix send_one_rtcp_sr() wrote the frame itself and treated a short
 * count as an error the caller ignored, so 10 bytes could leave and the client
 * parser stayed one frame out of step for the rest of the session. The fix
 * queues the whole frame in the (then empty) FullFdWriter and lets it drain in
 * order ahead of every later RTP packet.
 *
 * Includes rtsp.c directly (the functions under test are static) and limits
 * write() per call with -Wl,--wrap=write, over a real socketpair, so the bytes
 * checked below are the bytes a client would receive.
 *
 * Build/run: tests/run_rtsp_tests.sh (ARM musl cross gcc + qemu-arm), or see
 * that script's gcc arguments. */
#define _GNU_SOURCE
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../rtsp.c"

/* ---- stubs for symbols rtsp.c expects from other translation units ---- */
int g_cfg_idr_on_play = 1;
int venc_request_idr(int chn) { (void)chn; return 0; }

/* No device in this test: any ioctl (TIOCOUTQ and friends) must fail cleanly. */
int __wrap_ioctl(int fd, unsigned long req, ...)
{
    (void)fd; (void)req;
    errno = ENOTTY;
    return -1;
}

ssize_t __real_write(int fd, const void *buf, size_t len);

/* Caps for write() calls made on g_limit_fd: 0 means "socket would block".
 * Calls beyond the list reuse the last entry, so g_ncap == 1 + {0} is a
 * permanently full socket. */
#define MAX_CAPS 8
static int    g_limit_fd = -1;
static size_t g_caps[MAX_CAPS];
static int    g_ncap;
static int    g_icap;

ssize_t __wrap_write(int fd, const void *buf, size_t len)
{
    if (fd != g_limit_fd)
        return __real_write(fd, buf, len);
    size_t cap = g_caps[g_icap < g_ncap ? g_icap : g_ncap - 1];
    if (g_icap < g_ncap) g_icap++;
    if (cap == 0) { errno = EAGAIN; return -1; }
    if (cap > len) cap = len;
    return __real_write(fd, buf, cap);
}

static void limit_reset(int fd, const size_t *caps, int n)
{
    g_limit_fd = fd;
    g_ncap = n;
    g_icap = 0;
    for (int i = 0; i < n && i < MAX_CAPS; i++) g_caps[i] = caps[i];
}

static void limit_off(void) { g_limit_fd = -1; g_ncap = g_icap = 0; }

static int g_fail;
#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        g_fail++; \
        printf("    FAIL %s:%d: %s -- ", __FILE__, __LINE__, #cond); \
        printf(__VA_ARGS__); printf("\n"); \
    } \
} while (0)

/* Frame handed to send_one_rtcp_sr, recorded from a fully successful send. */
static const uint32_t SR_NTP_SEC   = 0x11223344u;
static const uint32_t SR_NTP_FRAC  = 0x55667788u;
static const uint32_t SR_RTP_TS    = 0x99aabbccu;
static const uint32_t SR_PKT_COUNT = 7u;
static const uint32_t SR_OCTETS    = 900u;
static const uint32_t SR_SSRC      = 0xdeadbeefu;
static const int      SR_CHANNEL   = 1;

#define FRAME_LEN (4 + SMOLRTSP_RTCP_SR_SIZE_BASE)
static uint8_t g_expect[FRAME_LEN];

static void client_init(Client *c, int fd)
{
    memset(c, 0, sizeof *c);
    c->socket_fd          = fd;
    c->video_chn          = 0;
    c->video_is_tcp       = true;
    c->audio_is_tcp       = false;
    c->video_rtcp_channel = SR_CHANNEL;
    c->audio_rtcp_channel = -1;
    c->rtcp_udp_fd        = -1;
    c->rtp_udp_fd         = -1;
    c->audio_rtcp_udp_fd  = -1;
    c->audio_rtp_udp_fd   = -1;
    fw_init(&c->fw, fd);
}

static int send_sr(Client *c)
{
    return send_one_rtcp_sr(c, 0, SR_NTP_SEC, SR_NTP_FRAC, SR_RTP_TS,
                            SR_PKT_COUNT, SR_OCTETS, SR_SSRC);
}

/* Read exactly n bytes, waiting briefly; returns the count read. */
static ssize_t read_exact(int fd, uint8_t *out, size_t n)
{
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, out + got, n - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

static void new_pair(int sv[2])
{
    sv[0] = sv[1] = -1;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair failed");
    /* Reading end never blocks: every write under test is synchronous, so a
     * short read means the bytes really are not there. */
    fcntl(sv[1], F_SETFL, fcntl(sv[1], F_GETFL, 0) | O_NONBLOCK);
}

/* a. the exact bug: 10 bytes accepted, then the remaining 22. One intact
 *    32-byte frame must come out, and nothing may stay queued. */
static void case_partial_split(void)
{
    printf("case a: SR accepted as 10 + 22 bytes (the N1 signature)\n");
    int sv[2]; new_pair(sv);
    const size_t caps[] = { 10, 22 };
    limit_reset(sv[0], caps, 2);

    Client c; client_init(&c, sv[0]);
    int rc = send_sr(&c);
    limit_off();

    CHECK(rc == 0, "rc=%d (expected 0: a partial write is not fatal)", rc);
    CHECK(c.fw.used == 0, "coalescer should be empty, used=%zu", c.fw.used);

    uint8_t got[FRAME_LEN + 8];
    ssize_t n = read_exact(sv[1], got, sizeof got);
    CHECK(n == (ssize_t)FRAME_LEN, "read %zd bytes, expected %d", n, FRAME_LEN);
    if (n >= (ssize_t)FRAME_LEN)
        memcpy(g_expect, got, FRAME_LEN);   /* the reference frame */

    close(sv[0]); close(sv[1]);
}

/* b. framing: `$ <ch> <len>` then a well-formed SR. */
static void case_framing(void)
{
    printf("case b: interleaved framing and SR fields\n");
    CHECK(g_expect[0] == 0x24, "frame[0]=0x%02x, expected 0x24 '$'", g_expect[0]);
    CHECK(g_expect[1] == (uint8_t)SR_CHANNEL, "frame[1]=%u, expected channel %d",
          g_expect[1], SR_CHANNEL);
    unsigned len = ((unsigned)g_expect[2] << 8) | g_expect[3];
    CHECK(len == SMOLRTSP_RTCP_SR_SIZE_BASE, "declared length %u, expected %u",
          len, (unsigned)SMOLRTSP_RTCP_SR_SIZE_BASE);
    CHECK(g_expect[4] == 0x80, "SR version/RC byte 0x%02x, expected 0x80", g_expect[4]);
    CHECK(g_expect[5] == 200, "SR payload type %u, expected 200", g_expect[5]);
    unsigned words = ((unsigned)g_expect[6] << 8) | g_expect[7];
    CHECK(words == SMOLRTSP_RTCP_SR_SIZE_BASE / 4 - 1, "length_words %u, expected %u",
          words, (unsigned)(SMOLRTSP_RTCP_SR_SIZE_BASE / 4 - 1));
    /* SSRC follows the 8-byte common+header prefix, in network order. */
    uint32_t ssrc = ((uint32_t)g_expect[8] << 24) | ((uint32_t)g_expect[9] << 16) |
                    ((uint32_t)g_expect[10] << 8) | g_expect[11];
    CHECK(ssrc == SR_SSRC, "ssrc 0x%08x, expected 0x%08x", ssrc, SR_SSRC);
    uint32_t ntp_sec = ((uint32_t)g_expect[12] << 24) | ((uint32_t)g_expect[13] << 16) |
                       ((uint32_t)g_expect[14] << 8) | g_expect[15];
    CHECK(ntp_sec == SR_NTP_SEC, "ntp_sec 0x%08x, expected 0x%08x", ntp_sec, SR_NTP_SEC);
}

/* c. 10 bytes out, socket then full: the rest must stay queued, in order, and
 *    drain before the next packet is written. */
static void case_partial_queued(void)
{
    printf("case c: 10 bytes out, socket full, tail queued and drained in order\n");
    int sv[2]; new_pair(sv);
    const size_t caps[] = { 10, 0 };
    limit_reset(sv[0], caps, 2);

    Client c; client_init(&c, sv[0]);
    int rc = send_sr(&c);

    CHECK(rc == 0, "rc=%d (expected 0: tail still queued)", rc);
    CHECK(c.fw.used == FRAME_LEN - 10, "queued=%zu, expected %zu",
          c.fw.used, (size_t)(FRAME_LEN - 10));

    uint8_t got[FRAME_LEN];
    ssize_t n = read_exact(sv[1], got, 10);
    CHECK(n == 10, "peer read %zd bytes, expected 10", n);
    CHECK(memcmp(got, g_expect, 10) == 0, "first 10 bytes are wrong");

    /* The next turn: socket accepts again, the tail drains. No RTP/RTSP byte
     * may be written before it, which is exactly what fw_flush_nb guarantees. */
    limit_off();
    CHECK(fw_flush_nb(&c.fw) == 0, "flush of the tail should complete");
    CHECK(c.fw.used == 0, "queued=%zu after drain", c.fw.used);

    n = read_exact(sv[1], got + 10, FRAME_LEN - 10);
    CHECK(n == FRAME_LEN - 10, "peer read %zd tail bytes, expected %zu",
          n, (size_t)(FRAME_LEN - 10));
    CHECK(memcmp(got, g_expect, FRAME_LEN) == 0,
          "reassembled frame differs from the intact one");

    close(sv[0]); close(sv[1]);
}

/* d. socket takes only part of the pending media: the SR is skipped
 *    (return 0), never interleaved into the middle of a pending frame, and
 *    the pending bytes always leave first. */
static void case_media_pending(void)
{
    printf("case d: pending media flush, SR skipped, then sent in order\n");
    int sv[2]; new_pair(sv);

    Client c; client_init(&c, sv[0]);
    const uint8_t media[8] = { 0x24, 0x00, 0x00, 0x04, 0xde, 0xad, 0xbe, 0xef };
    memcpy(c.fw.buf, media, sizeof media);
    c.fw.used = sizeof media;

    /* 4 bytes out, then the socket refuses the rest: the coalescer keeps 4
     * bytes, so fw_flush_nb() reports "still pending" and the SR is skipped. */
    const size_t caps[] = { 4, 0 };
    limit_reset(sv[0], caps, 2);
    int rc = send_sr(&c);

    CHECK(rc == 0, "rc=%d (expected 0: SR skipped while media is pending)", rc);
    CHECK(c.fw.used == 4, "queued=%zu, expected 4 pending media bytes", c.fw.used);

    uint8_t got[FRAME_LEN];
    ssize_t n = read_exact(sv[1], got, 4);
    CHECK(n == 4, "peer read %zd media bytes, expected 4", n);
    if (n == 4) CHECK(memcmp(got, media, 4) == 0, "media bytes changed");

    /* Nothing else may have overtaken the pending bytes. */
    n = read(sv[1], got, sizeof got);
    CHECK(n <= 0, "peer saw %zd unexpected bytes behind the pending media", n);

    /* Drain the media, then the next SR has an empty coalescer. */
    limit_off();
    CHECK(fw_flush_nb(&c.fw) == 0, "pending media should drain");
    n = read_exact(sv[1], got, 4);
    CHECK(n == 4 && memcmp(got, media + 4, 4) == 0,
          "tail media bytes wrong (n=%zd)", n);

    CHECK(send_sr(&c) == 0, "SR after drain should send");
    n = read_exact(sv[1], got, FRAME_LEN);
    CHECK(n == FRAME_LEN && memcmp(got, g_expect, FRAME_LEN) == 0,
          "SR after drain is not the intact frame (n=%zd)", n);

    close(sv[0]); close(sv[1]);
}

/* e. a stalled client at SR time: nothing accepted for FWRITER_STALL_MS makes
 *    the SR write fatal, which is what makes handle_client() close the client
 *    with reason "rtcp_sr". (The coalescer already holds media, so the first
 *    flush inside send_one_rtcp_sr() is the one that reports the stall.) */
static void case_stall(void)
{
    printf("case e: %d ms without progress is a fatal SR write\n", FWRITER_STALL_MS);
    int sv[2]; new_pair(sv);
    const size_t caps[] = { 0 };
    limit_reset(sv[0], caps, 1);

    Client c; client_init(&c, sv[0]);
    const uint8_t media[8] = { 0x24, 0x00, 0x00, 0x04, 0xde, 0xad, 0xbe, 0xef };
    memcpy(c.fw.buf, media, sizeof media);
    c.fw.used = sizeof media;
    /* Age the progress stamp as if the socket had been full for too long. */
    c.fw.last_progress_ms = fw_now_ms() - (FWRITER_STALL_MS + 100);

    int rc = send_sr(&c);

    CHECK(rc == -1, "rc=%d (expected -1: stall budget exhausted)", rc);
    CHECK(c.fw.used == sizeof media,
          "queued=%zu, expected the pending media untouched (%zu)",
          c.fw.used, sizeof media);
    CHECK(fw_flush_nb(&c.fw) == -1, "a still-starved socket must still report a stall");

    /* The queue is intact, not truncated: once the socket moves again, the
     * exact pending bytes drain (a stalled client is closed, but nothing is
     * corrupted and no partial frame is left behind). */
    limit_off();
    c.fw.last_progress_ms = fw_now_ms();
    CHECK(fw_flush_nb(&c.fw) == 0, "flush should complete once progress resumes");
    uint8_t got[FRAME_LEN];
    ssize_t n = read_exact(sv[1], got, sizeof media);
    CHECK(n == (ssize_t)sizeof media && memcmp(got, media, sizeof media) == 0,
          "media after stall recovery is not intact (n=%zd)", n);

    close(sv[0]); close(sv[1]);
}

static void case_stall_constant(void)
{
    printf("case f: FWRITER_STALL_MS is still %d ms (deferred by the ov8 audit)\n",
           FWRITER_STALL_MS);
    CHECK(FWRITER_STALL_MS == 4000, "FWRITER_STALL_MS=%d, expected 4000",
          FWRITER_STALL_MS);
}

int main(void)
{
    clock_anchor();
    case_partial_split();
    case_framing();
    case_partial_queued();
    case_media_pending();
    case_stall();
    case_stall_constant();
    printf(g_fail ? "RESULT: FAIL (%d checks)\n" : "RESULT: PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
