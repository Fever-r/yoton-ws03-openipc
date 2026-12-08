/* pts_reg.h - presentation-timestamp regularizer for the ch1 (/sub) encoder.
 *
 * WHY
 * ---
 * ak_isp.ko stamps one shared per-device capture time (dev+0xa2c/0xa30) at
 * frame start.  ch0 (SLICE mode) is sent from that IRQ, so its stamp is
 * always the frame-start instant.  ch1 (/sub, FRAME mode) copies the same
 * shared value later, from frame-done.  When a kernel IRQ-off section (for
 * example dmesg's logbuf_lock) delays the frame-start IRQ past the ~1-2 ms
 * vertical-blanking window, ch1 frame N is stamped with T(N+1) and frame
 * N+1 is stamped with T(N+1) as well.  seq_no stays continuous and no frame
 * is lost: the only symptom is a PTS pair (66-70 ms, 0.0 ms) on /sub, which
 * a player renders as a one-frame freeze followed by a one-frame skip.
 *
 * WHAT
 * ----
 * A small, allocation-free, integer-only state machine that maps the raw
 * kernel-derived capture instants of ch1 onto a monotonic timeline whose
 * cadence is the encoder's true frame period:
 *
 *   - it learns period_us from clean seq_delta==1 steps (snaps on the first
 *     observation, then a two-speed EMA: a slow average for whole-millisecond
 *     quantisation jitter, an immediate snap when two consecutive raw deltas
 *     agree on a different rate, e.g. a 30 <-> 24 fps day/night switch);
 *   - a step whose prediction error stays inside +-period/2 is an inlier and
 *     is followed with a 1/2 gain, so |out - raw| decays to well under 1 ms
 *     and the RTP cadence stays at the true frame period;
 *   - a step outside that window is a displaced stamp: it is rejected, the
 *     output advances by exactly one period, and the following frame (which
 *     repeats the same raw stamp) then lands back inside the window, so the
 *     (66-70 ms, 0.0 ms) pair becomes two normal periods;
 *   - four consecutive outliers mean a real, sustained timeline shift (ISP
 *     restart, or a stall without a seq jump): the state resyncs to the raw
 *     clock in one honest catch-up step instead of fighting it forever;
 *   - seq_delta > 1 is a genuine encoder drop or an idle-skip resume and
 *     always resyncs to raw_us, so a real missing frame is never hidden;
 *   - the emitted value is strictly greater than the previous one for every
 *     advancing frame, so no duplicate or backwards RTP timestamp can leave
 *     the process.
 *
 * WHAT IT MUST NOT DO
 * -------------------
 * The caller keeps feeding the RAW kernel ms timestamp to venc_note_frame(),
 * so venc.ch1_ts_gaps keeps reporting the real ISP displacement count.  ch0
 * is not touched at all: it never had the problem, and its timeline is the
 * one the audio/RTCP anchor was verified against.
 *
 * Only ch1's RTP timeline is regularized.  The value returned here is the
 * single CLOCK_MONOTONIC instant used for mono_us, rtp_ts and the RTCP SR
 * mapping, so audio sync and SR stay coherent with one clock.
 */
#ifndef PTS_REG_H
#define PTS_REG_H

#include <stdint.h>

/* Default until the first clean step is observed (30 fps). */
#define PTS_REG_PERIOD_DEFAULT_US 33333
/* Plausible frame periods: 10 fps .. 66 fps. */
#define PTS_REG_PERIOD_MIN_US     15000
#define PTS_REG_PERIOD_MAX_US    100000
/* Smallest output advance; keeps RTP timestamps strictly increasing. */
#define PTS_REG_MIN_STEP_US        1000
/* Consecutive rejected outliers after which the state resyncs to raw. */
#define PTS_REG_STREAK_MAX            4
/* Largest catch-up step after a sustained shift, as period + period/2.
 * A resync still adopts the new phase, but a shared-clock step of one period
 * (seen live: ch0_ts_gaps +1, 66 ms on BOTH streams, no frame lost) must not
 * become a 2-period jump on /sub.  The remainder is left to the inlier loop,
 * which closes it at the 1/2 gain over the next few frames. */
#define PTS_REG_CATCHUP_EXTRA_NUM     1
#define PTS_REG_CATCHUP_EXTRA_DEN     2
/* Inlier tracking gain: 1/2 of the prediction error per frame. */
#define PTS_REG_GAIN_SHIFT            1
/* Slow period EMA: 1/8 of the residual per clean, consistent step. */
#define PTS_REG_PERIOD_SHIFT          3
/* |raw_delta - period| above period/8 is a rate change, not jitter. */
#define PTS_REG_RATE_BAND_SHIFT       3
/* Two raw deltas this close to each other are one trustworthy observation. */
#define PTS_REG_DELTA_AGREE_SHIFT     3

typedef struct {
    int      init;              /* a first frame has been seen            */
    int      period_valid;      /* period_us came from a real observation */
    int      prev_delta_valid;
    int      resync_next;       /* pts_reg_skip() asked for a raw resync  */
    uint32_t prev_seq;
    uint32_t streak;            /* consecutive rejected outliers          */
    int64_t  prev_raw_us;
    int64_t  prev_out_us;
    int64_t  prev_delta_us;
    int32_t  period_us;
    /* counters, for a bounded log line and for tests */
    uint32_t inliers;           /* frames followed (normal)               */
    uint32_t regularized;       /* displaced stamps replaced              */
    uint32_t resyncs;           /* drops / idle resume / sustained shift  */
    uint32_t stale;             /* repeated or backwards seq_no           */
} pts_reg_t;

typedef struct {
    int32_t  period_us;
    uint32_t inliers;
    uint32_t regularized;
    uint32_t resyncs;
    uint32_t stale;
} pts_reg_stats_t;

static inline void pts_reg_init(pts_reg_t *r)
{
    r->init = 0;
    r->period_valid = 0;
    r->prev_delta_valid = 0;
    r->resync_next = 0;
    r->prev_seq = 0;
    r->streak = 0;
    r->prev_raw_us = 0;
    r->prev_out_us = 0;
    r->prev_delta_us = 0;
    r->period_us = PTS_REG_PERIOD_DEFAULT_US;
    r->inliers = 0;
    r->regularized = 0;
    r->resyncs = 0;
    r->stale = 0;
}

/* The pump released frames nobody will watch (no client) or dropped one it
 * could not index: keep the learned period, forget the cadence.  The next
 * frame resyncs to its raw stamp (its seq_delta is > 1 anyway). */
static inline void pts_reg_skip(pts_reg_t *r)
{
    if (!r->init)
        return;
    r->streak = 0;
    r->resync_next = 1;
}

/* Map one ch1 frame (seq_no, raw_us) onto the regularized timeline.
 * raw_us is CLOCK_MONOTONIC microseconds, already offset by
 * venc_ms_to_mono().  Returns a strictly increasing value for every
 * advancing seq_no. */
static inline int64_t pts_reg_update(pts_reg_t *r, uint32_t seq_no, int64_t raw_us)
{
    int32_t d;
    int64_t out_us, pred_us, err_us, raw_delta, half;

    if (!r->init) {
        r->init = 1;
        r->prev_seq = seq_no;
        r->prev_raw_us = raw_us;
        r->prev_out_us = raw_us;
        r->prev_delta_valid = 0;
        r->streak = 0;
        r->resync_next = 0;
        return raw_us;
    }

    /* int32 subtraction handles the uint32 seq_no wrap: +1 stays +1. */
    d = (int32_t)(seq_no - r->prev_seq);
    if (d <= 0) {
        /* A repeated or older seq_no must not move the timeline backwards. */
        out_us = r->prev_out_us + PTS_REG_MIN_STEP_US;
        r->prev_out_us = out_us;
        r->prev_delta_valid = 0;
        r->stale++;
        return out_us;
    }

    if (d > 1 || r->resync_next) {
        /* Real drop (seq_delta > 1) or resume after an idle skip: follow the
         * raw clock exactly so a missing frame is never hidden. */
        out_us = raw_us;
        if (out_us <= r->prev_out_us)
            out_us = r->prev_out_us + PTS_REG_MIN_STEP_US;
        r->prev_out_us = out_us;
        r->prev_raw_us = raw_us;
        r->prev_seq = seq_no;
        r->prev_delta_valid = 0;
        r->streak = 0;
        r->resync_next = 0;
        r->resyncs++;
        return out_us;
    }

    raw_delta = raw_us - r->prev_raw_us;
    if (!r->period_valid &&
        raw_delta >= PTS_REG_PERIOD_MIN_US && raw_delta <= PTS_REG_PERIOD_MAX_US) {
        r->period_us = (int32_t)raw_delta;
        r->period_valid = 1;
    }

    pred_us = r->prev_out_us + r->period_us;
    err_us  = raw_us - pred_us;
    half    = r->period_us / 2;

    if (err_us <= half && err_us >= -half) {
        /* Normal frame: follow it with a 1/2 gain, never below the minimum
         * step.  The output cadence stays on the learned period. */
        out_us = pred_us + err_us / (1 << PTS_REG_GAIN_SHIFT);
        if (out_us <= r->prev_out_us + PTS_REG_MIN_STEP_US)
            out_us = r->prev_out_us + PTS_REG_MIN_STEP_US;

        if (raw_delta >= PTS_REG_PERIOD_MIN_US && raw_delta <= PTS_REG_PERIOD_MAX_US) {
            int64_t agree = r->period_us >> PTS_REG_DELTA_AGREE_SHIFT;
            if (r->prev_delta_valid &&
                raw_delta - r->prev_delta_us <= agree &&
                r->prev_delta_us - raw_delta <= agree) {
                int64_t diff = raw_delta - r->period_us;
                int64_t band = r->period_us >> PTS_REG_RATE_BAND_SHIFT;
                if (diff > band || diff < -band) {
                    /* Two consecutive deltas agree on a new rate: day/night
                     * switch.  Snap instead of waiting for the EMA. */
                    r->period_us = (int32_t)raw_delta;
                } else {
                    r->period_us += (int32_t)(diff / (1 << PTS_REG_PERIOD_SHIFT));
                }
                if (r->period_us < PTS_REG_PERIOD_MIN_US)
                    r->period_us = PTS_REG_PERIOD_MIN_US;
                if (r->period_us > PTS_REG_PERIOD_MAX_US)
                    r->period_us = PTS_REG_PERIOD_MAX_US;
            }
            r->prev_delta_us = raw_delta;
            r->prev_delta_valid = 1;
        } else {
            r->prev_delta_valid = 0;
        }
        r->streak = 0;
        r->inliers++;
    } else {
        /* Displaced stamp: reject it, advance exactly one period. */
        r->prev_delta_valid = 0;
        r->streak++;
        if (r->streak >= PTS_REG_STREAK_MAX) {
            /* Sustained shift, not a one-frame displacement: adopt the new
             * phase, but never in one oversized jump - the inlier loop closes
             * the remainder at the 1/2 gain. */
            int64_t max_step = r->period_us +
                               (r->period_us * PTS_REG_CATCHUP_EXTRA_NUM) /
                                   PTS_REG_CATCHUP_EXTRA_DEN;
            out_us = raw_us;
            if (out_us > r->prev_out_us + max_step)
                out_us = r->prev_out_us + max_step;
            if (out_us <= r->prev_out_us + PTS_REG_MIN_STEP_US)
                out_us = r->prev_out_us + PTS_REG_MIN_STEP_US;
            r->streak = 0;
            r->resyncs++;
        } else {
            out_us = pred_us;
            r->regularized++;
        }
    }

    r->prev_out_us = out_us;
    r->prev_raw_us = raw_us;
    r->prev_seq = seq_no;
    return out_us;
}

static inline void pts_reg_stats(const pts_reg_t *r, pts_reg_stats_t *out)
{
    out->period_us   = r->period_us;
    out->inliers     = r->inliers;
    out->regularized = r->regularized;
    out->resyncs     = r->resyncs;
    out->stale       = r->stale;
}

#endif /* PTS_REG_H */
