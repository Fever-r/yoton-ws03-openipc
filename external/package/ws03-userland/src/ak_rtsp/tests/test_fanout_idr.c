/* Host unit test: startup-IDR reuse must not span a span of frames that the
 * idle path dropped.  Includes rtsp.c directly (static functions under test);
 * ioctl is intercepted at link time with -Wl,--wrap=ioctl.
 * Build/run: an internal run_idr_tests.sh (not published). */
#include "../rtsp.c"

/* ---- stubs for symbols rtsp.c expects from other translation units ---- */
int   g_cfg_idr_on_play = 1;
static int g_idr_requests;
int venc_request_idr(int chn) { (void)chn; g_idr_requests++; return 0; }

/* ---- fake encoder ---- */
#define FAKE_PHYS 0x1000u
#define FAKE_SIZE (1u << 20)
static uint8_t g_fake_ring[FAKE_SIZE];
static struct { int type; uint32_t ts_ms; uint32_t len; int valid; } g_q;
static int g_released;

int __wrap_ioctl(int fd, unsigned long req, ...)
{
    (void)fd;
    if (req == VENC_IOCTL_GET_STREAM) {
        /* the code under test passes `struct venc_stream_req *` as 3rd arg */
        va_list ap; va_start(ap, req);
        struct venc_stream_req *r = va_arg(ap, struct venc_stream_req *);
        va_end(ap);
        if (!g_q.valid) return -1;
        r->len = (int32_t)g_q.len;
        r->ts_lo = (int32_t)g_q.ts_ms;
        r->ts_hi = 0;
        r->frame_type_raw = g_q.type;
        r->frame_offset = (int32_t)FAKE_PHYS;
        g_q.valid = 0;
        return 0;
    }
    if (req == VENC_IOCTL_RELEASE_STREAM) { g_released++; return 0; }
    return -1;
}

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("    FAIL %s:%d: %s -- ", __FILE__, __LINE__, #c); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define TS0 100000u
static void reset(void)
{
    /* zero the whole fan-out (every field, including any new ones), keep ring */
    uint8_t *ring = g_fanout[0].ring; uint32_t rb = g_fanout[0].ring_bytes;
    memset(&g_fanout[0], 0, sizeof g_fanout[0]);
    pthread_mutex_init(&g_fanout[0].lock, NULL);
    g_fanout[0].ring = ring; g_fanout[0].ring_bytes = rb;
    g_ms_init[0] = 0;
    g_idr_requests = 0;
    g_active_clients = 1;
}

/* Push one encoder frame (idr or P) with encoder time TS0+rel_ms through the
 * real poll_one_venc().  Returns the fan-out write_seq afterwards. */
static uint32_t feed(int idr, uint32_t rel_ms)
{
    static const uint8_t sps[] = {0,0,0,1,0x67,0x42,0x00,0x1f,0xe9};
    static const uint8_t pps[] = {0,0,0,1,0x68,0xce,0x3c,0x80};
    uint32_t len = 0;
    memset(g_fake_ring, 0xAA, 512);
    if (idr) {
        memcpy(g_fake_ring, sps, sizeof sps); len += sizeof sps;
        memcpy(g_fake_ring + len, pps, sizeof pps); len += sizeof pps;
        static const uint8_t sl[] = {0,0,0,1,0x65,0x88};
        memcpy(g_fake_ring + len, sl, sizeof sl); len += sizeof sl;
    } else {
        static const uint8_t sl[] = {0,0,0,1,0x41,0x9a};
        memcpy(g_fake_ring, sl, sizeof sl); len = sizeof sl;
    }
    len += 100;                        /* payload; 0xAA never forms a start code */
    g_q.type = idr ? FRAME_TYPE_I : FRAME_TYPE_P;
    g_q.ts_ms = TS0 + rel_ms; g_q.len = len; g_q.valid = 1;
    poll_one_venc(0, 3, g_fake_ring, FAKE_PHYS, FAKE_SIZE, MAX_MAIN_FRAME);
    return g_fanout[0].write_seq;
}

static void sleep_until_mono(uint64_t t_us)
{
    uint64_t n;
    while ((n = mono_now_us()) < t_us) {
        struct timespec ts = {0, (long)(t_us - n) * 1000L};
        nanosleep(&ts, NULL);
    }
}

static uint64_t mono_of(uint32_t seq) { return g_fanout[0].idx[seq % FANOUT_FRAMES].mono_us; }

static void new_client(Client *c)
{
    memset(c, 0, sizeof *c);
    c->video_chn = 0;
}

static void fanout_boot(void)
{
    pthread_mutex_init(&g_fanout[0].lock, NULL);
    g_fanout[0].ring_bytes = MAIN_RING_BYTES;
    g_fanout[0].ring = malloc(MAIN_RING_BYTES);
}

/* a. quick reconnect after an idle skip */
static void case_a(void)
{
    printf("case a: quick reconnect (155 ms) after idle skip\n");
    reset();
    feed(1, 0); feed(0, 33); feed(0, 66);               /* seq 0 (IDR),1,2 */
    g_active_clients = 0;
    for (int i = 0; i < 5; i++) feed(0, 100 + 33 * (uint32_t)i); /* skipped */
    CHECK(g_fanout[0].write_seq == 3, "write_seq=%u (skipped frames must not be indexed)", g_fanout[0].write_seq);
    g_active_clients = 1;
    feed(0, 266);                                       /* seq 3 */
    sleep_until_mono(mono_of(0) + 155000);
    Client c; new_client(&c);
    int r = video_fetch(&c);
    CHECK(r == 0, "fetch returned %d, expected 0 (must not send old IDR)", r);
    CHECK(g_idr_requests == 1, "idr requests=%d, expected 1", g_idr_requests);
    CHECK(c.wait_idr, "wait_idr should be true");
    CHECK(!c.tx_active, "no frame must be armed");
    CHECK(c.video_seq == g_fanout[0].write_seq, "video_seq=%u expected %u (no pre-gap frames)", c.video_seq, g_fanout[0].write_seq);
    /* fresh IDR arrives: client must start exactly on it */
    feed(1, 300);                                       /* seq 4 */
    r = video_fetch(&c);
    CHECK(r == 1 && c.tx_is_idr && c.video_seq == 5, "r=%d is_idr=%d video_seq=%u (want 1,1,5)", r, c.tx_is_idr, c.video_seq);
    free(c.scratch);
}

/* b. cold reconnect, continuous encoder, IDR too old */
static void case_b(void)
{
    printf("case b: cold reconnect (>400 ms)\n");
    reset();
    feed(1, 0); feed(0, 33);
    sleep_until_mono(mono_of(0) + 450000);
    Client c; new_client(&c);
    int r = video_fetch(&c);
    CHECK(r == 0, "fetch returned %d, expected 0", r);
    CHECK(g_idr_requests == 1, "idr requests=%d, expected 1", g_idr_requests);
    CHECK(c.wait_idr, "wait_idr should be true");
    free(c.scratch);
}

/* c. second viewer joins mid-stream, no skip: reuse IDR */
static void case_c(void)
{
    printf("case c: continuous viewer, join 250 ms after IDR, no skip\n");
    reset();
    feed(1, 0);
    for (int i = 1; i <= 7; i++) feed(0, 33 * (uint32_t)i);
    sleep_until_mono(mono_of(0) + 250000);
    Client c; new_client(&c);
    int r = video_fetch(&c);
    CHECK(r == 1, "fetch returned %d, expected 1", r);
    CHECK(c.tx_is_idr, "tx_is_idr should be set");
    CHECK(c.video_seq == 1, "video_seq=%u, expected IDR seq+1 = 1", c.video_seq);
    CHECK(c.tx_ts == g_fanout[0].idx[0].rtp_ts, "tx_ts is not the IDR's rtp ts");
    CHECK(g_idr_requests == 0, "idr requests=%d, expected 0", g_idr_requests);
    free(c.scratch);
}

/* d. IDR is the first frame after the gap (seq == contig_from): reusable */
static void case_d(void)
{
    printf("case d: IDR right after the gap (seq == contig_from)\n");
    reset();
    feed(1, 0); feed(0, 33);
    g_active_clients = 0;
    for (int i = 0; i < 5; i++) feed(0, 66 + 33 * (uint32_t)i); /* skipped */
    g_active_clients = 1;
    feed(1, 231);                                       /* seq 2 */
    feed(0, 264);                                       /* seq 3 */
    CHECK(g_fanout[0].write_seq == 4 && g_fanout[0].idx[2].is_idr,
          "write_seq=%u (want 4), idx[2].is_idr=%d", g_fanout[0].write_seq, g_fanout[0].idx[2].is_idr);
    sleep_until_mono(mono_of(2) + 100000);
    Client c; new_client(&c);
    int r = video_fetch(&c);
    CHECK(r == 1 && c.tx_is_idr, "r=%d tx_is_idr=%d (want 1,1)", r, c.tx_is_idr);
    CHECK(c.video_seq == 3, "video_seq=%u, expected 3", c.video_seq);
    CHECK(g_idr_requests == 0, "idr requests=%d, expected 0", g_idr_requests);
    free(c.scratch);
}

/* e. encoder clock AHEAD of mono_now_us: IDR stamped 200 ms in the future.
 * Unsigned age wrapped here and refused a fresh IDR. */
static void case_e(void)
{
    printf("case e: continuous viewer, IDR stamped 200 ms in the FUTURE\n");
    reset();
    feed(1, 0);
    for (int i = 1; i <= 3; i++) feed(0, 33 * (uint32_t)i);
    g_fanout[0].idx[0].mono_us = mono_now_us() + 200000;
    Client c; new_client(&c);
    int r = video_fetch(&c);
    CHECK(r == 1, "fetch returned %d, expected 1", r);
    CHECK(c.tx_is_idr, "tx_is_idr should be set");
    CHECK(c.video_seq == 1, "video_seq=%u, expected IDR seq+1 = 1", c.video_seq);
    CHECK(g_idr_requests == 0, "idr requests=%d, expected 0", g_idr_requests);
    CHECK(g_fanout[0].idx[0].mono_us > mono_now_us(), "RTP stamp must not be clamped");
    free(c.scratch);
}

/* f. future-stamped IDR that lies BEFORE contig_from (idle skip): no reuse */
static void case_f(void)
{
    printf("case f: future-stamped IDR before contig_from (idle skip)\n");
    reset();
    feed(1, 0); feed(0, 33); feed(0, 66);
    g_active_clients = 0;
    for (int i = 0; i < 5; i++) feed(0, 100 + 33 * (uint32_t)i); /* skipped */
    g_active_clients = 1;
    feed(0, 266);
    g_fanout[0].idx[0].mono_us = mono_now_us() + 200000;
    Client c; new_client(&c);
    int r = video_fetch(&c);
    CHECK(r == 0, "fetch returned %d, expected 0", r);
    CHECK(g_idr_requests == 1, "idr requests=%d, expected 1", g_idr_requests);
    CHECK(c.wait_idr, "wait_idr should be true");
    CHECK(c.video_seq == g_fanout[0].write_seq, "video_seq=%u expected %u", c.video_seq, g_fanout[0].write_seq);
    free(c.scratch);
}

/* g. genuinely old IDR (450 ms in the past), viewer present: age bound holds */
static void case_g(void)
{
    printf("case g: continuous viewer, IDR 450 ms old\n");
    reset();
    feed(1, 0);
    for (int i = 1; i <= 3; i++) feed(0, 33 * (uint32_t)i);
    g_fanout[0].idx[0].mono_us = mono_now_us() - 450000;
    Client c; new_client(&c);
    int r = video_fetch(&c);
    CHECK(r == 0, "fetch returned %d, expected 0", r);
    CHECK(g_idr_requests == 1, "idr requests=%d, expected 1", g_idr_requests);
    CHECK(c.wait_idr, "wait_idr should be true");
    free(c.scratch);
}

int main(void)
{
    clock_anchor();
    fanout_boot();
    case_a(); case_b(); case_c(); case_d();
    case_e(); case_f(); case_g();
    printf(g_fail ? "RESULT: FAIL (%d checks)\n" : "RESULT: PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
