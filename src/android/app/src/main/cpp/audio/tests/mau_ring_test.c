/*
 * mau_ring_test.c - simulated-time test of the jitter buffer (mau_ring.h):
 * a producer writes bursts of a sine at one clock, a reader pulls device
 * bursts at another, and the test checks that the fill settles at the
 * target, nothing underruns once primed, and the tone stays clean.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "../mau_ring.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static int run(const char *name, double in_rate, double out_rate, double ppm, uint32_t in_burst, uint32_t out_burst,
               double target, double seconds, double jitter_ms)
{
    static int16_t ringbuf[65536 * 2];
    struct mau_ring r;
    mau_ring_init(&r, ringbuf, 65536, 2);
    struct mau_reader rd;
    mau_reader_init(&rd, 2, in_rate, out_rate, target);

    double t_in = 0, t_out = 0, t_ideal = 0; /* producer jitters around an ideal schedule */
    double in_period = in_burst / in_rate;
    double out_period = out_burst / (out_rate * (1 + ppm * 1e-6));
    double phase = 0, f = 440.0;
    int16_t in[8192 * 2], out[8192 * 2];
    double prev = 0;
    int have_prev = 0;
    double max_step = 0;
    uint32_t min_fill = 1u << 30, max_fill = 0;
    double fill_sum = 0;
    long fill_n = 0;
    uint32_t underruns_after_settle = 0;
    srand(1);
    while (t_out < seconds) {
        if (t_in <= t_out) {
            for (uint32_t i = 0; i < in_burst; i++) {
                int16_t v = (int16_t)(10000 * sin(phase));
                phase += 2 * M_PI * f / in_rate;
                in[2 * i] = in[2 * i + 1] = v;
            }
            mau_ring_write(&r, in, in_burst);
            double j = jitter_ms > 0 ? ((double)rand() / RAND_MAX) * jitter_ms / 1000.0 : 0;
            t_ideal += in_period;
            t_in = t_ideal + j;
        } else {
            uint32_t before = rd.underruns;
            mau_reader_pull(&rd, &r, out, out_burst);
            if (t_out > 2.0) {
                underruns_after_settle += rd.underruns - before;
                uint32_t fl = mau_ring_fill(&r);
                if (fl < min_fill) min_fill = fl;
                if (fl > max_fill) max_fill = fl;
                fill_sum += rd.avg_fill;
                fill_n++;
                for (uint32_t i = 0; i < out_burst; i++) {
                    double v = out[2 * i];
                    if (have_prev) {
                        double step = fabs(v - prev);
                        if (step > max_step) max_step = step;
                    }
                    prev = v;
                    have_prev = 1;
                }
            }
            t_out += out_period;
        }
    }
    /* A 440 Hz sine of amplitude 10000 changes by at most 2*pi*440*10000/rate per sample. */
    double allowed = 2 * M_PI * f * 10000 / out_rate * 1.3 + 2;
    double avg = fill_n ? fill_sum / fill_n : 0;
    int ok = underruns_after_settle == 0 && max_step <= allowed && fabs(avg - target) < target * 0.6;
    printf("%-28s %s fill avg %.0f (target %.0f) min %u max %u, adjust %+.0f ppm, max step %.0f (<= %.0f), "
           "underruns after settle %u\n",
           name, ok ? "PASS" : "FAIL", avg, target, min_fill, max_fill, rd.last_adjust * 1e6, max_step, allowed,
           underruns_after_settle);
    return ok ? 0 : 1;
}

int main(void)
{
    int fails = 0;
    fails += run("48k, +300 ppm, q=512", 48000, 48000, 300, 512, 192, 512 * 1.5 + 384 + 480, 30, 0);
    fails += run("48k, -500 ppm, q=1024", 48000, 48000, -500, 1024, 192, 1024 * 1.5 + 384 + 480, 30, 0);
    fails += run("48k, +200 ppm, q=256 jitter", 48000, 48000, 200, 256, 96, 256 * 1.5 + 192 + 240, 30, 3);
    fails += run("48k -> 44.1k (rate convert)", 48000, 44100, 100, 512, 441, 512 * 1.5 + 960 + 480, 30, 0);
    fails += run("mic 48k, q=512 pulls", 48000, 48000, -200, 240, 512, 512 + 480 + 480, 30, 1);
    printf("%s\n", fails ? "SOME FAILED" : "all passed");
    return fails ? 1 : 0;
}
