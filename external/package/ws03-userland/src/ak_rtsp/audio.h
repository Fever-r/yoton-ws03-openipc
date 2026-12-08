#pragma once
#include <stdint.h>
#include <stddef.h>

#define AUDIO_SAMPLE_RATE    8000
#define AUDIO_CHANNELS       1
#define AUDIO_BITS           16
#define AUDIO_PERIOD_SAMPLES 256
#define AUDIO_GATE_MAX       4096
#define AUDIO_MIC_GAIN_DEFAULT 2   /* fallback analog gain when no audio profile is applied */
#define AUDIO_PERIOD_BYTES   (AUDIO_PERIOD_SAMPLES * (AUDIO_BITS / 8) * AUDIO_CHANNELS)

typedef enum {
    AUDIO_CODEC_PCMU = 0,
    AUDIO_CODEC_PCMA = 1,
    AUDIO_CODEC_L16  = 2,
    AUDIO_CODEC_OFF  = 3,
} audio_codec_t;

struct audio_profile;
/* Adopt the active sensor's audio row (audio_dsp.h): the notch set the DSP
 * runs and the start-up values of audio.voice_filter / notch / gate_level /
 * mic_gain. Call once from main() before control_start() and audio_start();
 * NULL keeps the built-in SC3336 (ov13) chain. Logs the profile it applied. */
void audio_apply_profile(const struct audio_profile *p);
/* Name of the profile in use ("sc4336" / "sc3336"), for the audio.profile key. */
const char *audio_profile_name(void);

int  audio_start(void);
void audio_stop(void);

/* Multi-consumer sequence-based read: pass *io_seq = 0 on first call.
 * Returns 1 if a period was copied (and advances *io_seq), 0 if none ready, -1 if stopped. */
int  audio_read_seq(uint32_t *io_seq, int16_t *buf, size_t max_samples, size_t *out_samples);

/* Capture timeline (CLOCK_MONOTONIC, microseconds).  Each ring slot carries
 * the instant its first PCM sample was captured (read completion minus the
 * period duration), so RTP timestamps and RTCP SR can share the video clock. */
uint32_t audio_write_seq(void);
int      audio_slot_mono_us(uint32_t seq, uint64_t *mono_us);
/* Ring sequence whose slot timestamp is closest to `mono_us`; 0 if none. */
int      audio_find_seq_near(uint64_t mono_us, uint32_t *out_seq);

void          audio_set_codec(audio_codec_t c);
audio_codec_t audio_get_codec(void);
const char   *audio_codec_name(audio_codec_t c);
int           audio_parse_codec(const char *s, audio_codec_t *out);

void audio_set_gain_db(int db);
int  audio_get_gain_db(void);
void audio_set_mute(int mute);
int  audio_get_mute(void);
void audio_set_voice_filter(int on);
int audio_get_voice_filter(void);
void audio_set_notch(int on);
int audio_get_notch(void);
void audio_set_gate_level(int level);
int audio_get_gate_level(void);
/* Analog mic gain 0..7 (driver clamp). The capture thread applies a request
 * before its next read; GET returns the value the driver reports back. */
int audio_set_mic_gain(int gain);
int audio_get_mic_gain(void);
