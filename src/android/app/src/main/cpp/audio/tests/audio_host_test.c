/*
 * audio_host_test.c - runs the app's audio host on desktop Linux with the
 * fake device (audio_platform_fake.c), for end-to-end tests against the
 * real guest bridge and PipeWire.
 *
 *   audio_host_test SOCKET SECONDS OUT.wav [--mic-later]
 *
 * --mic-later starts without microphone permission and "grants" it 300 ms
 * after the host asks (MAH_EV_CAPTURE_WANTED), like the app does after the
 * Android dialog. Prints events and a final stats line as JSON.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "../audio_host.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern int16_t *fake_out_pcm;
extern size_t fake_out_frames;
extern int fake_out_channels, fake_out_rate;
extern pthread_mutex_t fake_out_lock;
extern int fake_output_opens, fake_input_opens;

static const char *ev_name(int ev)
{
    static const char *n[] = {"none", "client-connected", "client-gone", "playback-started", "playback-stopped",
                              "capture-wanted", "capture-started", "capture-stopped", "output-error", "input-error"};
    return ev >= 0 && ev < (int)(sizeof(n) / sizeof(n[0])) ? n[ev] : "?";
}

static void write_wav(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    pthread_mutex_lock(&fake_out_lock);
    uint32_t ch = fake_out_channels ? fake_out_channels : 2, rate = fake_out_rate ? fake_out_rate : 48000;
    uint32_t data = (uint32_t)(fake_out_frames * ch * 2);
    uint32_t v;
    fwrite("RIFF", 1, 4, f);
    v = 36 + data;
    fwrite(&v, 4, 1, f);
    fwrite("WAVEfmt ", 1, 8, f);
    v = 16;
    fwrite(&v, 4, 1, f);
    uint16_t s = 1;
    fwrite(&s, 2, 1, f);
    s = (uint16_t)ch;
    fwrite(&s, 2, 1, f);
    fwrite(&rate, 4, 1, f);
    v = rate * ch * 2;
    fwrite(&v, 4, 1, f);
    s = (uint16_t)(ch * 2);
    fwrite(&s, 2, 1, f);
    s = 16;
    fwrite(&s, 2, 1, f);
    fwrite("data", 1, 4, f);
    fwrite(&data, 4, 1, f);
    if (fake_out_pcm)
        fwrite(fake_out_pcm, 1, data, f);
    pthread_mutex_unlock(&fake_out_lock);
    fclose(f);
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s SOCKET SECONDS OUT.wav [--mic-later]\n", argv[0]);
        return 2;
    }
    int mic_later = argc > 4 && strcmp(argv[4], "--mic-later") == 0;
    struct mah_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.socket_path, sizeof(cfg.socket_path), "%s", argv[1]);
    cfg.margin_ms = getenv("MARGIN_MS") ? atoi(getenv("MARGIN_MS")) : 10;
    cfg.buffer_bursts = 2;
    cfg.mic_allowed = !mic_later;
    int r = mah_start(&cfg);
    if (r < 0) {
        fprintf(stderr, "mah_start: %d\n", r);
        return 1;
    }
    double seconds = atof(argv[2]);
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int grant_in = -1;
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        double el = (t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9;
        if (el >= seconds)
            break;
        int32_t arg = 0;
        int ev = mah_poll_event(100, &arg);
        if (ev) {
            printf("{\"t\":%.2f,\"event\":\"%s\",\"arg\":%d}\n", el, ev_name(ev), arg);
            fflush(stdout);
            if (ev == 5 /* capture-wanted */ && mic_later)
                grant_in = 3;
        }
        if (grant_in > 0 && --grant_in == 0) {
            printf("{\"t\":%.2f,\"event\":\"grant-mic\"}\n", el);
            mah_set_mic_allowed(1);
        }
    }
    char stats[1536];
    mah_stats_json(stats, sizeof(stats));
    printf("{\"stats\":%s,\"output_opens\":%d,\"input_opens\":%d}\n", stats, fake_output_opens, fake_input_opens);
    mah_stop();
    write_wav(argv[3]);
    return 0;
}
