#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <stdint.h>
#include <pthread.h>
#include <time.h>
#include <sched.h>

#include "ak_rtsp.h"
#include "ak_ioctls.h"
#include "audio.h"
#include "audio_dsp.h"

static int g_audio_fd = -1;
static int g_audio_playback_fd = -1;
static volatile int g_audio_running = 0;
static volatile int g_audio_thread_started = 0;
static pthread_t    g_audio_tid;

static volatile audio_codec_t g_codec   = AUDIO_CODEC_PCMU;
static volatile int           g_gain_db = 0;
static volatile int           g_mute    = 0;
/* ov13 defaults (owner listening test, 2026-12-07): speech bandpass on and
 * a soft expander at 218 PCM units, which cleaned the quiet-room hiss best
 * without cutting soft speech on the reference unit. */
static int g_voice_filter = 1, g_gate_level = 218;
/* Narrow notches for the fixed tones of the active sensor module
 * (audio_dsp.h: AUDIO_PROFILE_SC3336 keeps the ov13 2547 / 238.6 Hz pair;
 * AUDIO_PROFILE_SC4336 carries the lines measured on that module). On by
 * default after the RAM A/B and the owner's listening check. These three
 * values and the profile row below are replaced by audio_apply_profile(). */
static int g_notch = 1;
/* Active audio row. Written once from main() before the capture thread and
 * the control socket exist; the SC3336 (ov13) row is the fallback so a
 * build or test that never applies a profile still runs the shipped chain. */
static const struct audio_profile *g_profile = &AUDIO_PROFILE_SC3336;
/* Analog mic gain: the value the driver reports back (-1 = unknown) and a
 * pending request (-1 = none). Only the capture thread issues the ioctl,
 * between reads, so the control thread never races a blocked read(). */
static int g_mic_gain = -1, g_mic_gain_req = -1;

_Static_assert(AUDIO_SAMPLE_RATE == 8000, "audio bandpass coefficients need 8 kHz");

/* Fixed-point gain table for -20..+20 dB (scaled by 256: 256 = 0 dB = 1.0x) */
static const uint16_t GAIN_Q8[41] = {
    26,  29,  32,  36,  41,  46,  51,  57,  64,  72,
    81,  91, 102, 114, 128, 144, 162, 181, 204, 228,
   256, 287, 322, 362, 406, 456, 511, 574, 643, 722,
   810, 909,1020,1144,1284,1440,1616,1813,2034,2282, 2560
};

#define AUDIO_RING_SLOTS 64   /* 2.048 s at 256 samples/period: covers the
                                 video fan-out depth, so a viewer that starts
                                 at a held IDR can also reach the matching
                                 audio period. */
struct audio_slot {
    int16_t samples[AUDIO_PERIOD_SAMPLES];
    size_t  n_samples;
    uint64_t mono_us;   /* capture instant of sample 0 (CLOCK_MONOTONIC) */
};
static struct audio_slot g_ring[AUDIO_RING_SLOTS];
static volatile uint32_t g_ring_write = 0;

static uint64_t mono_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

void audio_set_codec(audio_codec_t c) { g_codec = c; }
audio_codec_t audio_get_codec(void)   { return g_codec; }

const char *audio_codec_name(audio_codec_t c) {
    switch (c) {
    case AUDIO_CODEC_PCMU: return "pcmu";
    case AUDIO_CODEC_PCMA: return "pcma";
    case AUDIO_CODEC_L16:  return "l16";
    default:               return "off";
    }
}

int audio_parse_codec(const char *s, audio_codec_t *out) {
    if (!strcmp(s, "pcmu")) { *out = AUDIO_CODEC_PCMU; return 0; }
    if (!strcmp(s, "pcma")) { *out = AUDIO_CODEC_PCMA; return 0; }
    if (!strcmp(s, "l16"))  { *out = AUDIO_CODEC_L16;  return 0; }
    if (!strcmp(s, "off"))  { *out = AUDIO_CODEC_OFF;  return 0; }
    return -1;
}

void audio_set_gain_db(int db) {
    if (db < -20) db = -20;
    if (db > 20)  db = 20;
    g_gain_db = db;
}
int  audio_get_gain_db(void) { return g_gain_db; }
void audio_set_mute(int m)   { g_mute = m ? 1 : 0; }
int  audio_get_mute(void)    { return g_mute; }
void audio_set_voice_filter(int on) { __atomic_store_n(&g_voice_filter, !!on, __ATOMIC_RELAXED); }
int audio_get_voice_filter(void) { return __atomic_load_n(&g_voice_filter, __ATOMIC_RELAXED); }
void audio_set_notch(int on) { __atomic_store_n(&g_notch, !!on, __ATOMIC_RELAXED); }
int audio_get_notch(void) { return __atomic_load_n(&g_notch, __ATOMIC_RELAXED); }
void audio_set_gate_level(int level)
{
    if (level < 0) level = 0;
    if (level > AUDIO_GATE_MAX) level = AUDIO_GATE_MAX;
    __atomic_store_n(&g_gate_level, level, __ATOMIC_RELAXED);
}
int audio_get_gate_level(void) { return __atomic_load_n(&g_gate_level, __ATOMIC_RELAXED); }

void audio_apply_profile(const struct audio_profile *p)
{
    if (!p) p = &AUDIO_PROFILE_SC3336;
    __atomic_store_n(&g_profile, p, __ATOMIC_RELEASE);
    __atomic_store_n(&g_voice_filter, !!p->voice_filter, __ATOMIC_RELAXED);
    __atomic_store_n(&g_notch, !!p->notch_on, __ATOMIC_RELAXED);
    audio_set_gate_level(p->gate_level);
    printf("[audio] profile %s: voice_filter=%d notch=%d (%u sections) gate_level=%d "
           "gate_floor=%d/4096 mic_gain=%d\n",
           p->name, p->voice_filter, p->notch_on, p->n_notch, audio_get_gate_level(),
           p->gate_floor, p->mic_gain);
}

const char *audio_profile_name(void)
{
    return __atomic_load_n(&g_profile, __ATOMIC_ACQUIRE)->name;
}

int audio_set_mic_gain(int gain)
{
    if (gain < 0 || gain > AKPCM_CAP_INPUT_GAIN_MAX) return -1;
    __atomic_store_n(&g_mic_gain_req, gain, __ATOMIC_RELEASE);
    return 0;
}
int audio_get_mic_gain(void) { return __atomic_load_n(&g_mic_gain, __ATOMIC_ACQUIRE); }

/* Capture fd owner only (init, then the capture thread). */
static void apply_mic_gain(int gain)
{
    int32_t v = gain, got = -1;
    if (ioctl(g_audio_fd, AKPCM_CAP_SET_INPUT_GAIN, &v) < 0)
        fprintf(stderr, "[audio] mic gain %d: set failed: %s\n", gain, strerror(errno));
    if (ioctl(g_audio_fd, AKPCM_CAP_GET_INPUT_GAIN, &got) < 0) {
        fprintf(stderr, "[audio] mic gain: readback failed: %s\n", strerror(errno));
        got = -1;
    }
    __atomic_store_n(&g_mic_gain, (int)got, __ATOMIC_RELEASE);
    printf("[audio] mic gain requested %d, driver reports %d\n", gain, (int)got);
}

#define AUDIO_IOC(step_name, expr) \
    do { \
        if ((expr) < 0) { \
            fprintf(stderr, "audio_init: step '%s' failed: %s (errno=%d)\n", \
                    step_name, strerror(errno), errno); \
            goto fail; \
        } \
    } while (0)

#define AUDIO_MAX_CONSECUTIVE_FAILS 5

static int audio_init_capture(void)
{
    g_audio_fd = open(DEV_PCM_CAPTURE, O_RDONLY | O_CLOEXEC);
    if (g_audio_fd < 0) {
        perror("audio_init: open " DEV_PCM_CAPTURE);
        return -1;
    }

    int32_t v;
    struct akpcm_pars pars;

    v = 2;
    AUDIO_IOC("SET_STATE(2)", ioctl(g_audio_fd, AKPCM_IOC_SET_STATE, &v));
    /* Unchecked, as before the alias fix: this call always was the gain
     * write (it used the swapped name), so the start-up order is unchanged. */
    const int mic_gain = __atomic_load_n(&g_profile, __ATOMIC_ACQUIRE)->mic_gain;
    v = mic_gain;
    (void)ioctl(g_audio_fd, AKPCM_CAP_SET_INPUT_GAIN, &v);

    memset(&pars, 0, sizeof(pars));
    pars.format       = 0;
    pars.rate         = AUDIO_SAMPLE_RATE;
    pars.channels     = AUDIO_CHANNELS;
    pars.bits         = AUDIO_BITS;
    pars.period_size  = AUDIO_PERIOD_BYTES;
    pars.period_count = 16;
    AUDIO_IOC("IOC_PREPARE", ioctl(g_audio_fd, AKPCM_IOC_GET_PARS, &pars));

    AUDIO_IOC("RESET_BUF(-1)", ioctl(g_audio_fd, AKPCM_IOC_RESET_BUF, (void *)(long)-1));
    AUDIO_IOC("IOC_RESUME", ioctl(g_audio_fd, AKPCM_IOC_SET_MODE, 0));

    v = AUDIO_SAMPLE_RATE;
    AUDIO_IOC("SET_RATE(8000)", ioctl(g_audio_fd, AKPCM_IOC_SET_RATE, &v));
    v = 2;
    AUDIO_IOC("SET_STATE(2)#2", ioctl(g_audio_fd, AKPCM_IOC_SET_STATE, &v));
    /* This step used to be a read under the swapped name. Re-apply the gain
     * after IOC_RESUME (the driver skips the register write when the cached
     * value already matches) and read it back for the log and the GET key. */
    apply_mic_gain(mic_gain);

    printf("[ak_rtsp] audio: %s capture active (%dHz/%dch/%dbit, codec=%s)\n",
           DEV_PCM_CAPTURE, AUDIO_SAMPLE_RATE, AUDIO_CHANNELS, AUDIO_BITS,
           audio_codec_name(g_codec));
    return 0;

fail:
    close(g_audio_fd);
    g_audio_fd = -1;
    return -1;
}

static void *audio_capture_loop(void *arg)
{
    (void)arg;
    int consecutive_fails = 0;
    struct audio_dsp dsp = {0};

    /* Keep the proven capture scheduling. Input gain (ioctl 0x30) is not
     * the DMA period count; IOC_PREPARE above requests 16 periods. */
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = 10;
    (void)pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    while (g_audio_running) {
        uint32_t w = g_ring_write;
        struct audio_slot *slot = &g_ring[w % AUDIO_RING_SLOTS];
        int want = __atomic_exchange_n(&g_mic_gain_req, -1, __ATOMIC_ACQ_REL);
        if (want >= 0)
            apply_mic_gain(want);
        ssize_t n = read(g_audio_fd, slot->samples, sizeof(slot->samples));
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("[audio] read");
            if (++consecutive_fails >= AUDIO_MAX_CONSECUTIVE_FAILS) {
                fprintf(stderr, "[audio] read failed %d times — stopping capture thread\n",
                        consecutive_fails);
                g_audio_running = 0;
                break;
            }
            usleep(200000);
            continue;
        }
        consecutive_fails = 0;
        if (n == 0) {
            usleep(10000);
            continue;
        }
        /* Stamp the moment read() returned, i.e. the END of the captured
         * period: the samples just read cover [t_read - ns/rate, t_read].
         * Taking the stamp before read() (as this did until 2026-11-30) put
         * the start of the period a whole 32 ms early, so audio led video by
         * one period in the RTP/RTCP timeline. */
        uint64_t t_read = mono_now_us();
        size_t ns = (size_t)n / sizeof(int16_t);
        if (g_mute) {
            memset(slot->samples, 0, ns * sizeof(int16_t));
            dsp = (struct audio_dsp){0};
        } else {
            audio_dsp_period(&dsp, __atomic_load_n(&g_profile, __ATOMIC_ACQUIRE),
                             slot->samples, ns, audio_get_voice_filter(),
                             audio_get_notch(), audio_get_gate_level());
            int db = g_gain_db;
            if (db != 0) {
                int q8 = GAIN_Q8[db + 20];
                for (size_t i = 0; i < ns; i++) {
                    int32_t v = ((int32_t)slot->samples[i] * q8) >> 8;
                    if (v > 32767) v = 32767;
                    if (v < -32768) v = -32768;
                    slot->samples[i] = (int16_t)v;
                }
            }
        }
        slot->n_samples = ns;
        /* Back-date by one period: read() returns as soon as the period is
         * complete, so sample 0 was captured ns/rate earlier. */
        slot->mono_us = t_read -
            (uint64_t)ns * 1000000ull / (uint64_t)AUDIO_SAMPLE_RATE;
        __sync_synchronize();
        g_ring_write = w + 1;
    }
    return NULL;
}

int audio_start(void)
{
    if (!g_cfg_enable_audio) {
        g_codec = AUDIO_CODEC_OFF;
        printf("[ak_rtsp] audio disabled via --no-audio\n");
        return 0;
    }
    if (audio_init_capture() < 0) return -1;

    /* Optional peer playback open ONLY when explicitly requested (--audio-peer-playback).
     * By default /dev/pcmC0D0p is left closed so ws03-audio can play tones/WAVs anytime! */
    if (g_cfg_audio_peer_pb) {
        g_audio_playback_fd = open(DEV_PCM_PLAYBACK, O_WRONLY | O_CLOEXEC);
    }

    g_ring_write = 0;
    g_audio_running = 1;
    if (pthread_create(&g_audio_tid, NULL, audio_capture_loop, NULL) != 0) {
        perror("[audio] pthread_create");
        g_audio_running = 0;
        if (g_audio_playback_fd >= 0) { close(g_audio_playback_fd); g_audio_playback_fd = -1; }
        close(g_audio_fd);
        g_audio_fd = -1;
        return -1;
    }
    g_audio_thread_started = 1;
    return 0;
}

void audio_stop(void)
{
    g_audio_running = 0;
    if (g_audio_thread_started) {
        pthread_join(g_audio_tid, NULL);
        g_audio_thread_started = 0;
    }
    if (g_audio_playback_fd >= 0) { close(g_audio_playback_fd); g_audio_playback_fd = -1; }
    if (g_audio_fd >= 0) { close(g_audio_fd); g_audio_fd = -1; }
}

int audio_read_seq(uint32_t *io_seq, int16_t *buf, size_t max_samples, size_t *out_samples)
{
    if (!g_audio_running || g_codec == AUDIO_CODEC_OFF) return -1;
    uint32_t w = g_ring_write;
    if (*io_seq == 0 && w > 0) *io_seq = (w > 2) ? (w - 2) : w;
    if (*io_seq >= w) return 0;
    /* Never serve a slot the ring has already wrapped past.  Keep the whole
     * 16-slot (512 ms) window available: PLAY alignment may pick a slot that
     * old, and the old half-window limit silently dropped those periods. */
    if (w - *io_seq >= AUDIO_RING_SLOTS)
        *io_seq = w - (AUDIO_RING_SLOTS - 1);

    struct audio_slot *slot = &g_ring[*io_seq % AUDIO_RING_SLOTS];
    size_t n = slot->n_samples;
    if (n > max_samples) n = max_samples;
    memcpy(buf, slot->samples, n * sizeof(int16_t));
    *out_samples = n;
    (*io_seq)++;
    return 1;
}

uint32_t audio_write_seq(void)
{
    return g_ring_write;
}

int audio_slot_mono_us(uint32_t seq, uint64_t *mono_us)
{
    uint32_t w = g_ring_write;
    if (!mono_us || seq >= w || w - seq > AUDIO_RING_SLOTS) return 0;
    const struct audio_slot *slot = &g_ring[seq % AUDIO_RING_SLOTS];
    if (slot->n_samples == 0) return 0;
    *mono_us = slot->mono_us;
    return 1;
}

int audio_find_seq_near(uint64_t mono_us, uint32_t *out_seq)
{
    uint32_t w = g_ring_write;
    if (!out_seq || w == 0) return 0;
    uint32_t first = (w > AUDIO_RING_SLOTS) ? (w - AUDIO_RING_SLOTS) : 0;
    uint64_t period = (uint64_t)AUDIO_PERIOD_SAMPLES * 1000000ull / AUDIO_SAMPLE_RATE;
    uint64_t prefer = (mono_us > period / 2) ? (mono_us - period / 2) : 0;
    uint32_t fallback = 0;
    int have_fallback = 0;
    for (uint32_t s = first; s < w; s++) {
        const struct audio_slot *slot = &g_ring[s % AUDIO_RING_SLOTS];
        if (slot->n_samples == 0) continue;
        /* First period at or just after the target: starting there lets audio
         * lag by a fraction of a period instead of leading by a hole. */
        if (slot->mono_us >= prefer) {
            *out_seq = s;
            return 1;
        }
        fallback = s;
        have_fallback = 1;
    }
    if (!have_fallback) return 0;
    *out_seq = fallback;   /* every slot is older: use the newest one */
    return 1;
}
