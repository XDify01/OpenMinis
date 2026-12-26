/*
 * audio_platform.h - the device side of the audio host: AAudio on Android
 * (audio_aaudio.c), a fake clocked device for the Linux test
 * (tests/audio_platform_fake.c).
 *
 * Callbacks run on the device's own thread (AAudio's real-time callback
 * thread): they must not block, allocate or take locks.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef MINIS_AUDIO_PLATFORM_H
#define MINIS_AUDIO_PLATFORM_H

#include <stdint.h>

enum map_dir {
    MAP_OUTPUT = 0,
    MAP_INPUT = 1,
};

enum map_input_preset {
    MAP_PRESET_GENERIC = 0,      /* plain microphone */
    MAP_PRESET_VOICE_COMM = 1,   /* echo cancellation, noise suppression (calls) */
    MAP_PRESET_UNPROCESSED = 2,  /* raw, where the phone supports it */
    MAP_PRESET_VOICE_RECOG = 3,  /* speech recognition tuning */
};

struct map_callbacks {
    /* Output: fill `out` with `frames` interleaved S16 frames. */
    void (*output)(void *ud, int16_t *out, int32_t frames);
    /* Input: `frames` interleaved S16 frames arrived. */
    void (*input)(void *ud, const int16_t *in, int32_t frames);
    /* The stream died (route change, Bluetooth gone, server restart). Called
     * on some device thread; the host reopens the stream from its own thread. */
    void (*error)(void *ud, enum map_dir dir, int32_t err);
};

struct map_stream_params {
    int32_t rate;     /* requested; 0 = device default */
    int32_t channels;
    int32_t preset;   /* input only: enum map_input_preset */
    int32_t exclusive; /* ask for an exclusive (MMAP) stream */
    int32_t buffer_bursts; /* output buffer size in device bursts (2..8) */
};

struct map_stream_info {
    int32_t rate;   /* actual */
    int32_t burst;  /* frames per device callback (typical) */
    int32_t buffer; /* frames of device buffering */
    int32_t mmap;   /* 1 if the stream got the low-latency MMAP path */
};

void map_init(const struct map_callbacks *cb, void *ud);
/* 0 on success, negative error code otherwise. */
int map_open(enum map_dir dir, const struct map_stream_params *p, struct map_stream_info *info);
void map_close(enum map_dir dir);
/* Frames the device has consumed / produced so far, -1 if unknown. */
int64_t map_frames_done(enum map_dir dir);
/* Short text for the last error, for logs. */
const char *map_error_text(int err);

#endif
