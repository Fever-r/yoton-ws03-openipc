/* SPDX-License-Identifier: MIT
 * ws03_audio.c - Open audio playback, tone generator, speaker amp control,
 * and standalone mic capture utility for Anyka AK3918AV130 (Yoton WS03).
 *
 * Uses the disassembly-verified ak_pcm ioctl sequence (AUDIO_RE_NOTES.md):
 *   IOC_SET_SOURCE(4) -> IOC_SET_GAIN -> IOC_SET_SPEAKER(1) ->
 *   IOC_PREPARE(akpcm_pars) -> IOC_RSTBUF -> IOC_RESUME -> write()
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define DEV_PLAYBACK "/dev/pcmC0D0p"
#define DEV_CAPTURE  "/dev/pcmC0D0c"
#define DEFAULT_AMP_GPIO 67 /* WS03 external amp enable: active-low (0=ON, 1=OFF) */

/* Disassembly-confirmed Anyka PCM ioctls */
#define AKPCM_IOC_SET_SOURCE     0x40045010UL
#define AKPCM_IOC_SET_GAIN       0x40045030UL
#define AKPCM_IOC_GET_GAIN       0x80045030UL
#define AKPCM_IOC_SET_SPEAKER    0x40045081UL
#define AKPCM_IOC_PREPARE        0x401c50e0UL
#define AKPCM_IOC_RESUME         0x000050e1UL
#define AKPCM_IOC_PAUSE          0x000050e2UL
#define AKPCM_IOC_RSTBUF         0x000050e3UL
#define AKPCM_IOC_GET_BUF_STATUS 0x801050e7UL

struct akpcm_pars {
    uint32_t format;       /* 0 = S16_LE */
    uint32_t rate;         /* 8000 / 16000 */
    uint32_t channels;     /* 1 = mono (playback_write expands to stereo), 2 = stereo */
    uint32_t bits;         /* 16 */
    uint32_t period_size;  /* multiple of 64 bytes */
    uint32_t period_count; /* e.g. 16 */
    uint32_t reserved;     /* 0 */
};

static volatile sig_atomic_t g_stop = 0;
static int g_active_amp_gpio = -1;

static const char *gpio_root(void) {
    const char *e = getenv("WS03_GPIO_ROOT");
    return (e && *e) ? e : "/sys/class/gpio";
}

static int sysfs_write(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    ssize_t n = write(fd, val, strlen(val));
    int err = errno;
    close(fd);
    return (n == (ssize_t)strlen(val)) ? 0 : -err;
}

static int amp_set(int gpio, int enable) {
    if (gpio < 0) return 0;
    char p[192], b[16];
    snprintf(p, sizeof(p), "%s/gpio%d/value", gpio_root(), gpio);
    if (access(p, F_OK) != 0) {
        char ex[192];
        snprintf(ex, sizeof(ex), "%s/export", gpio_root());
        snprintf(b, sizeof(b), "%d", gpio);
        sysfs_write(ex, b);
        usleep(20000);
    }
    snprintf(p, sizeof(p), "%s/gpio%d/direction", gpio_root(), gpio);
    /* Active-low: enable=1 drives "low" (0), enable=0 drives "high" (1) */
    if (sysfs_write(p, enable ? "low" : "high") == 0)
        return 0;
    snprintf(p, sizeof(p), "%s/gpio%d/value", gpio_root(), gpio);
    return sysfs_write(p, enable ? "0" : "1");
}

static int amp_get(int gpio) {
    if (gpio < 0) return 0;
    char p[192], b[8] = {0};
    snprintf(p, sizeof(p), "%s/gpio%d/value", gpio_root(), gpio);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return 0;
    return (b[0] == '0') ? 1 : 0; /* active-low */
}

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
    if (g_active_amp_gpio >= 0)
        amp_set(g_active_amp_gpio, 0);
}

static void apply_soft_vol(int16_t *samples, size_t n, int vol_db) {
    if (vol_db == 0) return;
    double scale = pow(10.0, (double)vol_db / 20.0);
    for (size_t i = 0; i < n; i++) {
        double v = (double)samples[i] * scale;
        if (v > 32767.0) v = 32767.0;
        if (v < -32768.0) v = -32768.0;
        samples[i] = (int16_t)lrint(v);
    }
}

static int open_playback_hw(uint32_t rate, int vol_db) {
    int fd = open(DEV_PLAYBACK, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        perror("open " DEV_PLAYBACK);
        return -1;
    }

    int src = 4; /* DAC source */
    ioctl(fd, AKPCM_IOC_SET_SOURCE, &src);

    /* Map vol_db (-20..20) coarsely to hardware gain 0..5 (default 4), fine via software */
    int hw_gain = 4;
    if (vol_db <= -12) hw_gain = 2;
    else if (vol_db >= 10) hw_gain = 5;
    ioctl(fd, AKPCM_IOC_SET_GAIN, &hw_gain);

    int spk = 1;
    ioctl(fd, AKPCM_IOC_SET_SPEAKER, &spk);

    struct akpcm_pars pars;
    memset(&pars, 0, sizeof(pars));
    pars.format       = 0;
    pars.rate         = rate;
    pars.channels     = 1;
    pars.bits         = 16;
    pars.period_size  = 1024; /* 512 samples = 64ms @ 8kHz, multiple of 64 */
    pars.period_count = 16;

    if (ioctl(fd, AKPCM_IOC_PREPARE, &pars) < 0) {
        perror("ioctl AKPCM_IOC_PREPARE");
        close(fd);
        return -1;
    }
    if (ioctl(fd, AKPCM_IOC_RSTBUF, 0) < 0)
        perror("ioctl AKPCM_IOC_RSTBUF (non-fatal)");
    if (ioctl(fd, AKPCM_IOC_RESUME, 0) < 0)
        perror("ioctl AKPCM_IOC_RESUME (non-fatal)");

    return fd;
}

static int play_pcm_buffer(const int16_t *pcm, size_t total_samples, uint32_t rate, int vol_db, int amp_gpio, const char *wav_dump_out) {
    if (wav_dump_out && *wav_dump_out) {
        /* Host test mode: write RIFF WAV instead of opening /dev/pcmC0D0p */
        FILE *f = fopen(wav_dump_out, "wb");
        if (!f) { perror("fopen wav_dump_out"); return 1; }
        uint32_t data_bytes = (uint32_t)(total_samples * 2);
        uint32_t riff_sz = 36 + data_bytes;
        uint32_t byte_rate = rate * 2;
        uint16_t fmt = 1, ch = 1, align = 2, bits = 16;
        uint32_t fmt_sz = 16;
        fwrite("RIFF", 1, 4, f); fwrite(&riff_sz, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
        fwrite(&fmt_sz, 4, 1, f); fwrite(&fmt, 2, 1, f); fwrite(&ch, 2, 1, f);
        fwrite(&rate, 4, 1, f); fwrite(&byte_rate, 4, 1, f); fwrite(&align, 2, 1, f);
        fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&data_bytes, 4, 1, f);
        int16_t chunk[512];
        size_t pos = 0;
        while (pos < total_samples) {
            size_t n = total_samples - pos;
            if (n > 512) n = 512;
            memcpy(chunk, pcm + pos, n * 2);
            apply_soft_vol(chunk, n, vol_db);
            fwrite(chunk, 2, n, f);
            pos += n;
        }
        fclose(f);
        printf("{\"ok\":true,\"wav_out\":\"%s\",\"samples\":%zu,\"rate\":%u}\n", wav_dump_out, total_samples, rate);
        return 0;
    }

    int fd = open_playback_hw(rate, vol_db);
    if (fd < 0) return 1;

    g_active_amp_gpio = amp_gpio;
    amp_set(amp_gpio, 1);
    usleep(30000); /* 30ms pop-suppression settle */

    int16_t period[512];
    size_t pos = 0;
    int rc = 0;
    while (pos < total_samples && !g_stop) {
        size_t n = total_samples - pos;
        if (n > 512) n = 512;
        memset(period, 0, sizeof(period));
        memcpy(period, pcm + pos, n * sizeof(int16_t));
        apply_soft_vol(period, n, vol_db);

        size_t bytes = 512 * sizeof(int16_t); /* full period aligned */
        size_t done = 0;
        while (done < bytes && !g_stop) {
            ssize_t w = write(fd, (const char *)period + done, bytes - done);
            if (w < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN) { usleep(10000); continue; }
                perror("playback write");
                rc = 1;
                break;
            }
            done += (size_t)w;
        }
        if (rc != 0) break;
        pos += n;
    }

    /* Push 2 silent periods & wait for hardware DMA ring to drain */
    memset(period, 0, sizeof(period));
    for (int i = 0; i < 2 && !g_stop && rc == 0; i++)
        (void)write(fd, period, sizeof(period));
    uint32_t drain_ms = (uint32_t)((512ULL * 6 * 1000ULL) / (rate ? rate : 8000));
    usleep(drain_ms * 1000);

    int spk_off = 0;
    ioctl(fd, AKPCM_IOC_PAUSE, 0);
    ioctl(fd, AKPCM_IOC_SET_SPEAKER, &spk_off);
    amp_set(amp_gpio, 0);
    g_active_amp_gpio = -1;
    close(fd);

    if (rc == 0)
        printf("{\"ok\":true,\"played_samples\":%zu,\"rate\":%u}\n", pos, rate);
    return rc;
}

static int cmd_tone(int freq, int ms, int vol_db, int amp_gpio, const char *wav_out) {
    uint32_t rate = 8000;
    if (freq > 3600) rate = 16000;
    size_t n = (size_t)rate * (size_t)ms / 1000;
    if (n < 64) n = 64;
    int16_t *buf = calloc(n, sizeof(int16_t));
    if (!buf) return 1;
    size_t fade = rate / 50; /* 20ms cosine/linear envelope to prevent speaker click */
    if (fade * 2 > n) fade = n / 4;
    for (size_t i = 0; i < n; i++) {
        double env = 1.0;
        if (fade > 0 && i < fade) env = (double)i / (double)fade;
        else if (fade > 0 && i + fade >= n) env = (double)(n - 1 - i) / (double)fade;
        double s = sin(2.0 * M_PI * (double)freq * (double)i / (double)rate);
        buf[i] = (int16_t)lrint(s * 18000.0 * env);
    }
    int rc = play_pcm_buffer(buf, n, rate, vol_db, amp_gpio, wav_out);
    free(buf);
    return rc;
}

#define CHIME_MAX_NOTES 16
#define CHIME_AMPLITUDE 18000.0
#define CHIME_FADE_MS   5

/* Render every note (plus the silent gaps between them) into ONE PCM buffer and
 * play it with a single play_pcm_buffer() call: the amp is switched on once and
 * off once, and every note has a 5 ms raised-cosine fade-in/out so no click. */
static int cmd_chime(int nnotes, const int *freq, const int *ms, int gap_ms,
                     int vol_db, int amp_gpio, const char *wav_out) {
    uint32_t rate = 8000;
    for (int k = 0; k < nnotes; k++)
        if (freq[k] > 3600) rate = 16000;

    size_t gap_n = (size_t)rate * (size_t)gap_ms / 1000;
    size_t total = 0;
    for (int k = 0; k < nnotes; k++) {
        total += (size_t)rate * (size_t)ms[k] / 1000;
        if (k + 1 < nnotes) total += gap_n;
    }
    int16_t *buf = calloc(total ? total : 1, sizeof(int16_t));
    if (!buf) return 1;

    size_t fade = (size_t)rate * CHIME_FADE_MS / 1000;
    size_t pos = 0;
    for (int k = 0; k < nnotes; k++) {
        size_t n = (size_t)rate * (size_t)ms[k] / 1000;
        size_t f = (fade * 2 > n) ? n / 2 : fade;
        if (freq[k] > 0) {
            for (size_t i = 0; i < n; i++) {
                double env = 1.0;
                if (f > 0 && i < f)
                    env = 0.5 * (1.0 - cos(M_PI * (double)i / (double)f));
                else if (f > 0 && i + f >= n)
                    env = 0.5 * (1.0 - cos(M_PI * (double)(n - 1 - i) / (double)f));
                double s = sin(2.0 * M_PI * (double)freq[k] * (double)i / (double)rate);
                buf[pos + i] = (int16_t)lrint(s * CHIME_AMPLITUDE * env);
            }
        } /* freq 0: rest, buffer already zero (calloc) */
        pos += n;
        if (k + 1 < nnotes) pos += gap_n; /* silence */
    }

    int rc = play_pcm_buffer(buf, total, rate, vol_db, amp_gpio, wav_out);
    free(buf);
    return rc;
}

/* Parse "freq:ms" strictly. Returns 0 on success. */
static int parse_note(const char *s, int *freq, int *ms) {
    char *end = NULL;
    errno = 0;
    long f = strtol(s, &end, 10);
    if (errno || end == s || *end != ':') return -1;
    const char *p = end + 1;
    long m = strtol(p, &end, 10);
    if (errno || end == p || *end != '\0') return -1;
    if (!(f == 0 || (f >= 20 && f <= 3800))) return -1;
    if (m < 10 || m > 5000) return -1;
    *freq = (int)f;
    *ms = (int)m;
    return 0;
}

static uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32le(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static int cmd_play(const char *path, uint32_t raw_rate, int vol_db, int amp_gpio, const char *wav_out) {
    FILE *f = (strcmp(path, "-") == 0) ? stdin : fopen(path, "rb");
    if (!f) { perror("fopen input"); return 1; }

    size_t cap = 65536, len = 0;
    uint8_t *raw = malloc(cap);
    if (!raw) { if (f != stdin) fclose(f); return 1; }
    for (;;) {
        if (len == cap) {
            if (cap >= 16 * 1024 * 1024) break;
            cap *= 2;
            uint8_t *nr = realloc(raw, cap);
            if (!nr) { free(raw); if (f != stdin) fclose(f); return 1; }
            raw = nr;
        }
        size_t got = fread(raw + len, 1, cap - len, f);
        len += got;
        if (got == 0) break;
    }
    if (f != stdin) fclose(f);
    if (len < 4) { free(raw); fprintf(stderr, "empty audio input\n"); return 1; }

    uint32_t rate = raw_rate ? raw_rate : 8000;
    uint16_t ch = 1, bits = 16;
    const uint8_t *pcm_bytes = raw;
    size_t pcm_len = len;

    if (len >= 44 && memcmp(raw, "RIFF", 4) == 0 && memcmp(raw + 8, "WAVE", 4) == 0) {
        size_t off = 12;
        int found_data = 0;
        while (off + 8 <= len) {
            uint32_t csz = rd32le(raw + off + 4);
            if (off + 8 + csz > len) csz = (uint32_t)(len - off - 8);
            if (memcmp(raw + off, "fmt ", 4) == 0 && csz >= 16) {
                uint16_t fmt = rd16le(raw + off + 8);
                if (fmt != 1) { fprintf(stderr, "unsupported WAV format %u (want PCM=1)\n", fmt); free(raw); return 1; }
                ch   = rd16le(raw + off + 10);
                rate = rd32le(raw + off + 12);
                bits = rd16le(raw + off + 22);
            } else if (memcmp(raw + off, "data", 4) == 0) {
                pcm_bytes = raw + off + 8;
                pcm_len = csz;
                found_data = 1;
                break;
            }
            off += 8 + csz + (csz & 1);
        }
        if (!found_data || bits != 16 || (ch != 1 && ch != 2)) {
            fprintf(stderr, "unsupported WAV layout (ch=%u bits=%u)\n", ch, bits);
            free(raw);
            return 1;
        }
    }

    size_t frames = pcm_len / (2 * ch);
    int16_t *mono = malloc(frames * sizeof(int16_t));
    if (!mono) { free(raw); return 1; }
    for (size_t i = 0; i < frames; i++) {
        if (ch == 1) {
            mono[i] = (int16_t)rd16le(pcm_bytes + i * 2);
        } else {
            int32_t l = (int16_t)rd16le(pcm_bytes + i * 4);
            int32_t r = (int16_t)rd16le(pcm_bytes + i * 4 + 2);
            mono[i] = (int16_t)((l + r) / 2);
        }
    }
    free(raw);

    /* Resample to 8000 or 16000 Hz if needed (Anyka DAC supports 8000/16000) */
    uint32_t hw_rate = (rate >= 12000) ? 16000 : 8000;
    int16_t *play_buf = mono;
    size_t play_n = frames;
    if (rate != hw_rate && rate > 0) {
        play_n = (size_t)((uint64_t)frames * hw_rate / rate);
        play_buf = malloc(play_n * sizeof(int16_t));
        if (!play_buf) { free(mono); return 1; }
        for (size_t i = 0; i < play_n; i++) {
            double src_pos = (double)i * (double)rate / (double)hw_rate;
            size_t idx = (size_t)src_pos;
            double frac = src_pos - (double)idx;
            int16_t s0 = mono[idx < frames ? idx : frames - 1];
            int16_t s1 = mono[(idx + 1) < frames ? (idx + 1) : frames - 1];
            play_buf[i] = (int16_t)lrint((double)s0 + frac * (double)(s1 - s0));
        }
        free(mono);
    }

    int rc = play_pcm_buffer(play_buf, play_n, hw_rate, vol_db, amp_gpio, wav_out);
    free(play_buf);
    return rc;
}

static int cmd_rec(const char *out_path, int secs, uint32_t rate, int hw_gain) {
    int fd = open(DEV_CAPTURE, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { perror("open " DEV_CAPTURE); return 1; }

    int src = 2; /* MIC */
    ioctl(fd, AKPCM_IOC_SET_SOURCE, &src);
    if (hw_gain >= 0 && hw_gain <= 7)
        ioctl(fd, AKPCM_IOC_SET_GAIN, &hw_gain);

    struct akpcm_pars pars;
    memset(&pars, 0, sizeof(pars));
    pars.format       = 0;
    pars.rate         = rate;
    pars.channels     = 1;
    pars.bits         = 16;
    pars.period_size  = 512;
    pars.period_count = 16;

    if (ioctl(fd, AKPCM_IOC_PREPARE, &pars) < 0) {
        perror("capture AKPCM_IOC_PREPARE");
        close(fd);
        return 1;
    }
    ioctl(fd, AKPCM_IOC_RSTBUF, (void *)(long)-1);
    ioctl(fd, AKPCM_IOC_RESUME, 0);

    size_t want_samples = (size_t)rate * (size_t)secs;
    int16_t *buf = calloc(want_samples, sizeof(int16_t));
    if (!buf) { close(fd); return 1; }

    size_t got = 0;
    while (got < want_samples && !g_stop) {
        size_t chunk = want_samples - got;
        if (chunk > 256) chunk = 256;
        ssize_t n = read(fd, buf + got, chunk * 2);
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("capture read");
            break;
        }
        if (n == 0) { usleep(10000); continue; }
        got += (size_t)n / 2;
    }
    close(fd);

    double sum_sq = 0.0;
    int peak = 0;
    for (size_t i = 0; i < got; i++) {
        int a = abs((int)buf[i]);
        if (a > peak) peak = a;
        sum_sq += (double)buf[i] * (double)buf[i];
    }
    double rms = (got > 0) ? sqrt(sum_sq / (double)got) : 0.0;
    double rms_db = (rms > 1.0) ? (20.0 * log10(rms / 32768.0)) : -96.0;

    FILE *f = fopen(out_path, "wb");
    if (!f) { perror("fopen out_path"); free(buf); return 1; }
    uint32_t data_bytes = (uint32_t)(got * 2), riff_sz = 36 + data_bytes, byte_rate = rate * 2, fmt_sz = 16;
    uint16_t fmt = 1, ch = 1, align = 2, bits = 16;
    fwrite("RIFF", 1, 4, f); fwrite(&riff_sz, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    fwrite(&fmt_sz, 4, 1, f); fwrite(&fmt, 2, 1, f); fwrite(&ch, 2, 1, f);
    fwrite(&rate, 4, 1, f); fwrite(&byte_rate, 4, 1, f); fwrite(&align, 2, 1, f);
    fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&data_bytes, 4, 1, f);
    fwrite(buf, 2, got, f);
    fclose(f);
    free(buf);

    printf("{\"ok\":true,\"file\":\"%s\",\"samples\":%zu,\"peak\":%d,\"rms_dbfs\":%.1f}\n",
           out_path, got, peak, rms_db);
    return (got > 0) ? 0 : 1;
}

int main(int argc, char **argv) {
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    if (argc < 2) {
        fprintf(stderr, "Usage:\n"
                        "  ws03-audio tone [freq_hz] [ms] [--vol -20..20] [--gpio 67|-1] [--wav-out path]\n"
                        "  ws03-audio chime <freq:ms> [freq:ms ...] [--gap 0..2000] [--vol -20..20] [--gpio 67|-1] [--wav-out path]\n"
                        "      1..16 notes; freq 0 = rest or 20..3800 Hz; ms 10..5000; default --gap 60 ms\n"
                        "  ws03-audio play <file.wav|-> [--rate 8000] [--vol -20..20] [--gpio 67|-1] [--wav-out path]\n"
                        "  ws03-audio rec <out.wav> [seconds] [--rate 8000] [--gain 0..7]\n"
                        "  ws03-audio amp <on|off|status> [--gpio 67]\n"
                        "  ws03-audio status\n");
        return 64;
    }

    int vol_db = 0, amp_gpio = DEFAULT_AMP_GPIO, hw_gain = 5;
    uint32_t rate = 8000;
    const char *wav_out = NULL;
    int gap_ms = 60;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--gap") == 0 && i + 1 < argc) gap_ms = atoi(argv[++i]);
        else if (strcmp(argv[i], "--vol") == 0 && i + 1 < argc) vol_db = atoi(argv[++i]);
        else if (strcmp(argv[i], "--gpio") == 0 && i + 1 < argc) amp_gpio = atoi(argv[++i]);
        else if (strcmp(argv[i], "--rate") == 0 && i + 1 < argc) rate = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--gain") == 0 && i + 1 < argc) hw_gain = atoi(argv[++i]);
        else if (strcmp(argv[i], "--wav-out") == 0 && i + 1 < argc) wav_out = argv[++i];
    }

    if (strcmp(argv[1], "status") == 0) {
        printf("{\"capture_dev\":%d,\"playback_dev\":%d,\"amp_gpio\":%d,\"amp_on\":%d}\n",
               access(DEV_CAPTURE, F_OK) == 0 ? 1 : 0,
               access(DEV_PLAYBACK, F_OK) == 0 ? 1 : 0,
               amp_gpio, amp_get(amp_gpio));
        return 0;
    }
    if (strcmp(argv[1], "amp") == 0) {
        const char *st = (argc >= 3) ? argv[2] : "status";
        if (strcmp(st, "on") == 0) { amp_set(amp_gpio, 1); printf("{\"amp_on\":1}\n"); return 0; }
        if (strcmp(st, "off") == 0) { amp_set(amp_gpio, 0); printf("{\"amp_on\":0}\n"); return 0; }
        printf("{\"amp_on\":%d}\n", amp_get(amp_gpio));
        return 0;
    }
    if (strcmp(argv[1], "tone") == 0) {
        int freq = (argc >= 3 && argv[2][0] != '-') ? atoi(argv[2]) : 880;
        int ms   = (argc >= 4 && argv[3][0] != '-') ? atoi(argv[3]) : 400;
        if (freq < 20) freq = 880;
        if (ms < 10) ms = 400;
        return cmd_tone(freq, ms, vol_db, amp_gpio, wav_out);
    }
    if (strcmp(argv[1], "chime") == 0) {
        int freq[CHIME_MAX_NOTES], ms[CHIME_MAX_NOTES], nn = 0;
        for (int i = 2; i < argc; i++) {
            if (strncmp(argv[i], "--", 2) == 0) {
                /* every option takes one value (which may start with '-') */
                if (i + 1 < argc) i++;
                continue;
            }
            if (nn >= CHIME_MAX_NOTES) {
                fprintf(stderr, "chime: at most %d notes\n", CHIME_MAX_NOTES);
                return 64;
            }
            if (parse_note(argv[i], &freq[nn], &ms[nn]) != 0) {
                fprintf(stderr, "chime: bad note '%s' (want freq:ms, freq 0 or 20..3800, ms 10..5000)\n", argv[i]);
                return 64;
            }
            nn++;
        }
        if (nn < 1) {
            fprintf(stderr, "chime: need at least one freq:ms note\n");
            return 64;
        }
        if (gap_ms < 0 || gap_ms > 2000) {
            fprintf(stderr, "chime: --gap must be 0..2000 ms\n");
            return 64;
        }
        if (vol_db < -20 || vol_db > 20) {
            fprintf(stderr, "chime: --vol must be -20..20\n");
            return 64;
        }
        return cmd_chime(nn, freq, ms, gap_ms, vol_db, amp_gpio, wav_out);
    }
    if (strcmp(argv[1], "play") == 0 && argc >= 3) {
        return cmd_play(argv[2], rate, vol_db, amp_gpio, wav_out);
    }
    if (strcmp(argv[1], "rec") == 0 && argc >= 3) {
        int secs = (argc >= 4 && argv[3][0] != '-') ? atoi(argv[3]) : 3;
        if (secs < 1) secs = 1;
        return cmd_rec(argv[2], secs, rate, hw_gain);
    }
    fprintf(stderr, "invalid arguments\n");
    return 64;
}
