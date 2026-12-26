/*
 * mau_ring.h - the jitter buffer used at both ends of the minis audio
 * bridge: a single-producer single-consumer ring of S16 frames, and a reader
 * that drains it at another clock's pace.
 *
 * The writer (socket thread) pushes whole packets. The reader (an audio
 * callback: AAudio on the host, a PipeWire process() in the guest) pulls
 * what its device needs. The two clocks never match exactly (the guest graph
 * runs on CLOCK_MONOTONIC, the phone's audio on its own crystal), so the
 * reader resamples by a tiny amount: it keeps a smoothed fill level and
 * nudges the ratio up to +-0.5 % to hold the fill at a target. Linear
 * interpolation is plenty at ratios this close to 1 (and the same code does
 * plain rate conversion, e.g. 44100 <-> 48000, when the device insists).
 *
 * Underrun: the reader outputs silence and waits until the fill is back at
 * the target before it plays again, so a starved stream gives one gap
 * instead of a storm of clicks.
 *
 * Header only, C11. Exists twice, identical (app and guest); see
 * minis_audio_proto.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef MAU_RING_H
#define MAU_RING_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define MAU_MAX_CHANNELS 8

struct mau_ring {
    int16_t *buf;      /* capacity * channels samples */
    uint32_t capacity; /* frames, power of two */
    uint32_t channels;
    _Atomic uint32_t wpos; /* frames ever written (wraps) */
    _Atomic uint32_t rpos; /* frames ever read (wraps) */
};

static inline uint32_t mau_pow2_at_least(uint32_t n)
{
    uint32_t p = 1;
    while (p < n && p < (1u << 30))
        p <<= 1;
    return p;
}

/* buf must hold capacity * channels samples; capacity must be a power of two. */
static inline void mau_ring_init(struct mau_ring *r, int16_t *buf, uint32_t capacity, uint32_t channels)
{
    r->buf = buf;
    r->capacity = capacity;
    r->channels = channels;
    atomic_store(&r->wpos, 0);
    atomic_store(&r->rpos, 0);
}

static inline uint32_t mau_ring_fill(struct mau_ring *r)
{
    return atomic_load_explicit(&r->wpos, memory_order_acquire) -
           atomic_load_explicit(&r->rpos, memory_order_acquire);
}

static inline uint32_t mau_ring_space(struct mau_ring *r)
{
    return r->capacity - mau_ring_fill(r);
}

/* Producer only. Writes all n frames or none; returns n or 0. */
static inline uint32_t mau_ring_write(struct mau_ring *r, const int16_t *src, uint32_t n)
{
    uint32_t w = atomic_load_explicit(&r->wpos, memory_order_relaxed);
    uint32_t rd = atomic_load_explicit(&r->rpos, memory_order_acquire);
    if (r->capacity - (w - rd) < n)
        return 0;
    uint32_t idx = w & (r->capacity - 1);
    uint32_t first = r->capacity - idx < n ? r->capacity - idx : n;
    memcpy(r->buf + (size_t)idx * r->channels, src, (size_t)first * r->channels * sizeof(int16_t));
    if (n > first)
        memcpy(r->buf, src + (size_t)first * r->channels, (size_t)(n - first) * r->channels * sizeof(int16_t));
    atomic_store_explicit(&r->wpos, w + n, memory_order_release);
    return n;
}

/* Consumer only: copy n frames starting `offset` frames after the read position. */
static inline void mau_ring_peek(struct mau_ring *r, int16_t *dst, uint32_t offset, uint32_t n)
{
    uint32_t rd = atomic_load_explicit(&r->rpos, memory_order_relaxed) + offset;
    uint32_t idx = rd & (r->capacity - 1);
    uint32_t first = r->capacity - idx < n ? r->capacity - idx : n;
    memcpy(dst, r->buf + (size_t)idx * r->channels, (size_t)first * r->channels * sizeof(int16_t));
    if (n > first)
        memcpy(dst + (size_t)first * r->channels, r->buf, (size_t)(n - first) * r->channels * sizeof(int16_t));
}

static inline void mau_ring_skip(struct mau_ring *r, uint32_t n)
{
    atomic_fetch_add_explicit(&r->rpos, n, memory_order_release);
}

/* Consumer only: drop everything buffered. */
static inline void mau_ring_drain(struct mau_ring *r)
{
    atomic_store_explicit(&r->rpos, atomic_load_explicit(&r->wpos, memory_order_acquire), memory_order_release);
}

/* ------------------------------------------------------------------ reader */

struct mau_reader {
    uint32_t channels;
    double nominal;  /* input rate / output rate */
    double ratio;    /* input frames consumed per output frame, right now */
    double pos;      /* position between cur (0) and the next ring frame (1) */
    int16_t cur[MAU_MAX_CHANNELS];
    int primed;      /* 0: buffering up to target before playing */
    double target;   /* fill to hold, in input frames */
    double avg_fill; /* smoothed fill, input frames */
    double out_rate;
    double max_adjust; /* largest relative ratio change, e.g. 0.005 */
    double gain;       /* relative ratio change per relative fill error */
    /* counters (read by other threads only for stats, so plain ints) */
    uint32_t underruns;
    uint32_t primes;
    double last_adjust;
};

static inline void mau_reader_init(struct mau_reader *rd, uint32_t channels, double in_rate, double out_rate,
                                   double target_frames)
{
    memset(rd, 0, sizeof(*rd));
    rd->channels = channels > MAU_MAX_CHANNELS ? MAU_MAX_CHANNELS : channels;
    rd->nominal = in_rate / out_rate;
    rd->ratio = rd->nominal;
    rd->out_rate = out_rate;
    rd->target = target_frames < 1 ? 1 : target_frames;
    rd->avg_fill = rd->target;
    rd->max_adjust = 0.005;
    rd->gain = 0.01;
}

/* Back to buffering (start of a stream, after a reconnect). */
static inline void mau_reader_reset(struct mau_reader *rd)
{
    rd->primed = 0;
    rd->pos = 0;
    rd->avg_fill = rd->target;
    memset(rd->cur, 0, sizeof(rd->cur));
}

/*
 * Fill `out` with n frames at the output rate. Returns the number of frames
 * that came from the ring (the rest is silence).
 */
static inline uint32_t mau_reader_pull(struct mau_reader *rd, struct mau_ring *r, int16_t *out, uint32_t n)
{
    const uint32_t ch = rd->channels;
    uint32_t fill = mau_ring_fill(r);

    if (!rd->primed) {
        if (fill < (uint32_t)rd->target || fill < 2) {
            memset(out, 0, (size_t)n * ch * sizeof(int16_t));
            return 0;
        }
        /* Start: the first ring frame becomes cur. */
        mau_ring_peek(r, rd->cur, 0, 1);
        mau_ring_skip(r, 1);
        fill--;
        rd->pos = 0;
        rd->primed = 1;
        rd->primes++;
        rd->avg_fill = fill;
    }

    /* Smooth the fill over about one second of output and steer the ratio. */
    double alpha = (double)n / rd->out_rate;
    if (alpha > 0.2)
        alpha = 0.2;
    rd->avg_fill += alpha * ((double)fill - rd->avg_fill);
    double err = (rd->avg_fill - rd->target) / rd->target;
    double adj = err * rd->gain;
    if (adj > rd->max_adjust)
        adj = rd->max_adjust;
    if (adj < -rd->max_adjust)
        adj = -rd->max_adjust;
    rd->last_adjust = adj;
    rd->ratio = rd->nominal * (1.0 + adj);

    /* Work in chunks so the scratch copy stays on the stack. */
    enum { CHUNK = 256 };
    int16_t scratch[(CHUNK * 2 + 4) * MAU_MAX_CHANNELS];
    uint32_t done = 0;
    while (done < n) {
        uint32_t want = n - done < CHUNK ? n - done : CHUNK;
        uint32_t maxwant = (uint32_t)((double)(CHUNK * 2) / (rd->ratio + 0.01));
        if (want > maxwant)
            want = maxwant ? maxwant : 1;
        /* Input frames this chunk reaches: positions pos .. pos + (want-1)*ratio. */
        double end = rd->pos + (double)want * rd->ratio;
        uint32_t consume = (uint32_t)end;               /* frames that become cur */
        uint32_t need = (uint32_t)(rd->pos + (want - 1) * rd->ratio) + 1; /* frames read */
        if (consume > need)
            need = consume;
        fill = mau_ring_fill(r);
        if (fill < need) {
            /* Underrun: play out what is left as silence and re-buffer. */
            memset(out + (size_t)done * ch, 0, (size_t)(n - done) * ch * sizeof(int16_t));
            rd->underruns++;
            rd->primed = 0;
            return done;
        }
        mau_ring_peek(r, scratch, 0, need);
        double pos = rd->pos;
        int16_t *o = out + (size_t)done * ch;
        for (uint32_t i = 0; i < want; i++) {
            uint32_t ip = (uint32_t)pos; /* 0: between cur and scratch[0] */
            double f = pos - ip;
            const int16_t *a = ip == 0 ? rd->cur : scratch + (size_t)(ip - 1) * ch;
            const int16_t *b = scratch + (size_t)ip * ch;
            for (uint32_t c = 0; c < ch; c++)
                o[i * ch + c] = (int16_t)((double)a[c] + ((double)b[c] - (double)a[c]) * f);
            pos += rd->ratio;
        }
        if (consume > 0) {
            memcpy(rd->cur, scratch + (size_t)(consume - 1) * ch, ch * sizeof(int16_t));
            mau_ring_skip(r, consume);
        }
        rd->pos = pos - consume;
        done += want;
    }
    return n;
}

#endif
