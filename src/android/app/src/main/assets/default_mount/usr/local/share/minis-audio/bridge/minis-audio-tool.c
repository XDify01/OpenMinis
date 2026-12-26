/*
 * minis-audio-tool - helpers for `minis-audio test`:
 *
 *   minis-audio-tool tone FREQ SECONDS [CHANNELS] > tone.wav
 *       a 48 kHz S16 WAV with a sine at FREQ Hz (-12 dBFS)
 *   minis-audio-tool analyze FILE.wav [SKIP_SECONDS]
 *       prints level (dBFS), the dominant frequency (zero crossings) and
 *       the longest run of digital silence, as KEY=VALUE lines
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void put32(FILE *f, uint32_t v) { fwrite(&v, 4, 1, f); }
static void put16(FILE *f, uint16_t v) { fwrite(&v, 2, 1, f); }

static int tone(double freq, double seconds, int channels)
{
    const uint32_t rate = 48000;
    uint32_t frames = (uint32_t)(seconds * rate);
    uint32_t bytes = frames * channels * 2;
    FILE *f = stdout;
    fwrite("RIFF", 1, 4, f);
    put32(f, 36 + bytes);
    fwrite("WAVEfmt ", 1, 8, f);
    put32(f, 16);
    put16(f, 1);
    put16(f, (uint16_t)channels);
    put32(f, rate);
    put32(f, rate * channels * 2);
    put16(f, (uint16_t)(channels * 2));
    put16(f, 16);
    fwrite("data", 1, 4, f);
    put32(f, bytes);
    for (uint32_t i = 0; i < frames; i++) {
        int16_t v = (int16_t)(8192 * sin(2 * M_PI * freq * i / rate));
        for (int c = 0; c < channels; c++)
            put16(f, (uint16_t)v);
    }
    return 0;
}

static int analyze(const char *path, double skip)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return 1;
    }
    uint8_t hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4)) {
        fprintf(stderr, "%s: not a WAV file\n", path);
        return 1;
    }
    uint16_t channels = 0, bits = 0;
    uint32_t rate = 0, data_len = 0;
    for (;;) {
        uint8_t ch[8];
        if (fread(ch, 1, 8, f) != 8)
            break;
        uint32_t len;
        memcpy(&len, ch + 4, 4);
        if (!memcmp(ch, "fmt ", 4)) {
            uint8_t fmt[40];
            size_t n = len < sizeof(fmt) ? len : sizeof(fmt);
            if (fread(fmt, 1, n, f) != n)
                break;
            if (len > n)
                fseek(f, len - n, SEEK_CUR);
            memcpy(&channels, fmt + 2, 2);
            memcpy(&rate, fmt + 4, 4);
            memcpy(&bits, fmt + 14, 2);
        } else if (!memcmp(ch, "data", 4)) {
            data_len = len;
            break;
        } else {
            fseek(f, len + (len & 1), SEEK_CUR);
        }
    }
    if (!channels || bits != 16 || !rate) {
        fprintf(stderr, "%s: need 16-bit PCM\n", path);
        return 1;
    }
    /* parecord writes 0xffffffff as the length of a stream it never closed. */
    uint64_t skip_frames = (uint64_t)(skip * rate);
    int16_t frame[16];
    uint64_t n = 0, crossings = 0, silent_run = 0, longest_silence = 0, counted = 0;
    double sum2 = 0, peak = 0;
    int prev_sign = 0;
    while (channels <= 16 && fread(frame, 2, channels, f) == channels) {
        if (data_len && data_len != 0xffffffffu && (n + 1) * channels * 2 > data_len)
            break;
        n++;
        if (n <= skip_frames)
            continue;
        double v = frame[0];
        counted++;
        sum2 += v * v;
        if (fabs(v) > peak)
            peak = fabs(v);
        int sign = v > 64 ? 1 : (v < -64 ? -1 : 0);
        if (sign && prev_sign && sign != prev_sign)
            crossings++;
        if (sign)
            prev_sign = sign;
        if (frame[0] == 0) {
            silent_run++;
            if (silent_run > longest_silence)
                longest_silence = silent_run;
        } else {
            silent_run = 0;
        }
    }
    fclose(f);
    double rms = counted ? sqrt(sum2 / counted) : 0;
    printf("frames=%llu\n", (unsigned long long)counted);
    printf("seconds=%.2f\n", (double)counted / rate);
    printf("rms_dbfs=%.1f\n", rms > 0 ? 20 * log10(rms / 32768.0) : -120.0);
    printf("peak_dbfs=%.1f\n", peak > 0 ? 20 * log10(peak / 32768.0) : -120.0);
    printf("frequency_hz=%.1f\n", counted ? crossings / 2.0 / ((double)counted / rate) : 0.0);
    printf("longest_silence_ms=%.1f\n", longest_silence * 1000.0 / rate);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "tone"))
        return tone(atof(argv[2]), atof(argv[3]), argc > 4 ? atoi(argv[4]) : 2);
    if (argc >= 3 && !strcmp(argv[1], "analyze"))
        return analyze(argv[2], argc > 3 ? atof(argv[3]) : 0);
    fprintf(stderr, "usage: minis-audio-tool tone FREQ SECONDS [CHANNELS] > file.wav\n"
                    "       minis-audio-tool analyze FILE.wav [SKIP_SECONDS]\n");
    return 2;
}
