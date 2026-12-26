/*
 * audio_platform_fake.c - a clocked stand-in for AAudio, for running the
 * audio host on desktop Linux against the real guest bridge.
 *
 * Output: a thread pulls `burst` frames every burst period, on a clock that
 * runs FAKE_OUT_PPM parts per million fast (the phone's crystal is never the
 * guest's CLOCK_MONOTONIC), and appends them to a buffer the test writes out
 * as a WAV file. Input: a thread pushes a 440 Hz tone (or 1 kHz with
 * FAKE_TONE=1000) at FAKE_IN_PPM.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "../audio_platform.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const struct map_callbacks *g_cb;
static void *g_ud;

struct fake_stream {
    pthread_t th;
    _Atomic int run;
    int open;
    enum map_dir dir;
    int rate, channels, burst;
    double ppm;
    _Atomic int64_t frames;
    int64_t fail_after; /* frames; simulate a route change once */
};

static struct fake_stream g_s[2];

/* Recorded output, read by the test. */
int16_t *fake_out_pcm;
size_t fake_out_frames, fake_out_cap;
int fake_out_channels, fake_out_rate;
pthread_mutex_t fake_out_lock = PTHREAD_MUTEX_INITIALIZER;
int fake_output_opens, fake_input_opens;

static void ts_add_ns(struct timespec *t, long ns)
{
    t->tv_nsec += ns;
    while (t->tv_nsec >= 1000000000L) {
        t->tv_nsec -= 1000000000L;
        t->tv_sec++;
    }
}

static void *stream_thread(void *arg)
{
    struct fake_stream *s = arg;
    int16_t buf[4096 * 8];
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    double period_ns = 1e9 * s->burst / (s->rate * (1.0 + s->ppm * 1e-6));
    double acc = 0;
    double phase = 0;
    double tone = getenv("FAKE_TONE") ? atof(getenv("FAKE_TONE")) : 440.0;
    while (atomic_load(&s->run)) {
        acc += period_ns;
        long step = (long)acc;
        acc -= step;
        ts_add_ns(&next, step);
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR) {
        }
        if (!atomic_load(&s->run))
            break;
        if (s->dir == MAP_OUTPUT) {
            g_cb->output(g_ud, buf, s->burst);
            pthread_mutex_lock(&fake_out_lock);
            if (fake_out_frames + s->burst > fake_out_cap) {
                fake_out_cap = (fake_out_cap + s->burst) * 2;
                fake_out_pcm = realloc(fake_out_pcm, fake_out_cap * s->channels * sizeof(int16_t));
            }
            memcpy(fake_out_pcm + fake_out_frames * s->channels, buf, (size_t)s->burst * s->channels * 2);
            fake_out_frames += s->burst;
            pthread_mutex_unlock(&fake_out_lock);
        } else {
            for (int i = 0; i < s->burst; i++) {
                int16_t v = (int16_t)(12000 * sin(phase));
                phase += 2 * M_PI * tone / s->rate;
                if (phase > 2 * M_PI)
                    phase -= 2 * M_PI;
                for (int c = 0; c < s->channels; c++)
                    buf[i * s->channels + c] = v;
            }
            g_cb->input(g_ud, buf, s->burst);
        }
        int64_t f = atomic_fetch_add(&s->frames, s->burst) + s->burst;
        if (s->fail_after > 0 && f >= s->fail_after) {
            s->fail_after = 0;
            g_cb->error(g_ud, s->dir, -899); /* like AAUDIO_ERROR_DISCONNECTED */
        }
    }
    return NULL;
}

void map_init(const struct map_callbacks *cb, void *ud)
{
    g_cb = cb;
    g_ud = ud;
}

int map_open(enum map_dir dir, const struct map_stream_params *p, struct map_stream_info *info)
{
    struct fake_stream *s = &g_s[dir];
    map_close(dir);
    const char *rate_env = getenv(dir == MAP_OUTPUT ? "FAKE_OUT_RATE" : "FAKE_IN_RATE");
    s->dir = dir;
    s->rate = rate_env ? atoi(rate_env) : (p->rate > 0 ? p->rate : 48000);
    s->channels = p->channels;
    s->burst = s->rate / 250; /* 4 ms, like a typical low-latency burst (192 @ 48k) */
    const char *ppm = getenv(dir == MAP_OUTPUT ? "FAKE_OUT_PPM" : "FAKE_IN_PPM");
    s->ppm = ppm ? atof(ppm) : (dir == MAP_OUTPUT ? 300.0 : -200.0);
    const char *fail = getenv(dir == MAP_OUTPUT ? "FAKE_OUT_FAIL_AFTER" : "FAKE_IN_FAIL_AFTER");
    static int failed_once[2];
    s->fail_after = (fail && !failed_once[dir]) ? atoll(fail) : 0;
    if (s->fail_after)
        failed_once[dir] = 1;
    atomic_store(&s->frames, 0);
    atomic_store(&s->run, 1);
    if (dir == MAP_OUTPUT) {
        fake_out_channels = s->channels;
        fake_out_rate = s->rate;
        fake_output_opens++;
    } else {
        fake_input_opens++;
    }
    if (pthread_create(&s->th, NULL, stream_thread, s) != 0)
        return -1;
    s->open = 1;
    if (info) {
        info->rate = s->rate;
        info->burst = s->burst;
        info->buffer = s->burst * (p->buffer_bursts > 0 ? p->buffer_bursts : 2);
        info->mmap = 0;
    }
    return 0;
}

void map_close(enum map_dir dir)
{
    struct fake_stream *s = &g_s[dir];
    if (!s->open)
        return;
    atomic_store(&s->run, 0);
    pthread_join(s->th, NULL);
    s->open = 0;
}

int64_t map_frames_done(enum map_dir dir)
{
    return g_s[dir].open ? atomic_load(&g_s[dir].frames) : -1;
}

const char *map_error_text(int err)
{
    return err == -899 ? "disconnected (fake)" : "fake error";
}
