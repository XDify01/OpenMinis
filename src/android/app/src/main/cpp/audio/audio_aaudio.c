/*
 * audio_aaudio.c - the audio host's device side on Android: one AAudio
 * output stream for playback, one input stream for the microphone.
 *
 * AAudio is API 26 (the app's minSdk). Usage, content type and input
 * preset are API 28, looked up with dlsym so the library still loads on
 * Android 8.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "audio_platform.h"

#include <aaudio/AAudio.h>
#include <android/log.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "MinisAudio", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "MinisAudio", __VA_ARGS__)

/* Constants from API 28 headers, spelled out so this builds against 26. */
#define MINIS_AAUDIO_USAGE_MEDIA 1
#define MINIS_AAUDIO_CONTENT_TYPE_MUSIC 2
#define MINIS_AAUDIO_INPUT_PRESET_GENERIC 1
#define MINIS_AAUDIO_INPUT_PRESET_VOICE_RECOGNITION 6
#define MINIS_AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION 7
#define MINIS_AAUDIO_INPUT_PRESET_UNPROCESSED 9

typedef void (*set_i32_fn)(AAudioStreamBuilder *, int32_t);
typedef bool (*is_mmap_fn)(AAudioStream *);

static const struct map_callbacks *g_cb;
static void *g_ud;
static AAudioStream *g_stream[2];
static _Atomic int64_t g_frames[2];
static set_i32_fn p_set_usage, p_set_content_type, p_set_input_preset;
static is_mmap_fn p_is_mmap;
static int g_syms_loaded;

static void load_syms(void)
{
    if (g_syms_loaded)
        return;
    g_syms_loaded = 1;
    void *lib = dlopen("libaaudio.so", RTLD_NOW | RTLD_NOLOAD);
    if (!lib)
        lib = dlopen("libaaudio.so", RTLD_NOW);
    if (!lib)
        return;
    p_set_usage = (set_i32_fn)dlsym(lib, "AAudioStreamBuilder_setUsage");
    p_set_content_type = (set_i32_fn)dlsym(lib, "AAudioStreamBuilder_setContentType");
    p_set_input_preset = (set_i32_fn)dlsym(lib, "AAudioStreamBuilder_setInputPreset");
    p_is_mmap = (is_mmap_fn)dlsym(lib, "AAudioStream_isMMapUsed");
}

static aaudio_data_callback_result_t data_cb(AAudioStream *s, void *ud, void *data, int32_t frames)
{
    enum map_dir dir = (enum map_dir)(intptr_t)ud;
    if (dir == MAP_OUTPUT)
        g_cb->output(g_ud, (int16_t *)data, frames);
    else
        g_cb->input(g_ud, (const int16_t *)data, frames);
    atomic_fetch_add_explicit(&g_frames[dir], frames, memory_order_relaxed);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void error_cb(AAudioStream *s, void *ud, aaudio_result_t err)
{
    /* Must not close the stream here: the host reopens it from its thread. */
    g_cb->error(g_ud, (enum map_dir)(intptr_t)ud, err);
}

void map_init(const struct map_callbacks *cb, void *ud)
{
    g_cb = cb;
    g_ud = ud;
    load_syms();
}

static int32_t preset_value(int32_t preset)
{
    switch (preset) {
    case MAP_PRESET_VOICE_COMM:
        return MINIS_AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION;
    case MAP_PRESET_UNPROCESSED:
        return MINIS_AAUDIO_INPUT_PRESET_UNPROCESSED;
    case MAP_PRESET_VOICE_RECOG:
        return MINIS_AAUDIO_INPUT_PRESET_VOICE_RECOGNITION;
    default:
        return MINIS_AAUDIO_INPUT_PRESET_GENERIC;
    }
}

int map_open(enum map_dir dir, const struct map_stream_params *p, struct map_stream_info *info)
{
    map_close(dir);
    AAudioStreamBuilder *b = NULL;
    aaudio_result_t r = AAudio_createStreamBuilder(&b);
    if (r != AAUDIO_OK)
        return r;
    AAudioStreamBuilder_setDirection(b, dir == MAP_OUTPUT ? AAUDIO_DIRECTION_OUTPUT : AAUDIO_DIRECTION_INPUT);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, p->channels);
    if (p->rate > 0)
        AAudioStreamBuilder_setSampleRate(b, p->rate);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(b, p->exclusive ? AAUDIO_SHARING_MODE_EXCLUSIVE : AAUDIO_SHARING_MODE_SHARED);
    if (dir == MAP_OUTPUT) {
        if (p_set_usage)
            p_set_usage(b, MINIS_AAUDIO_USAGE_MEDIA);
        if (p_set_content_type)
            p_set_content_type(b, MINIS_AAUDIO_CONTENT_TYPE_MUSIC);
    } else if (p_set_input_preset) {
        p_set_input_preset(b, preset_value(p->preset));
    }
    AAudioStreamBuilder_setDataCallback(b, data_cb, (void *)(intptr_t)dir);
    AAudioStreamBuilder_setErrorCallback(b, error_cb, (void *)(intptr_t)dir);
    AAudioStream *s = NULL;
    r = AAudioStreamBuilder_openStream(b, &s);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK) {
        LOGW("openStream(%s, %d Hz, %d ch) failed: %s", dir == MAP_OUTPUT ? "out" : "in", p->rate, p->channels,
             AAudio_convertResultToText(r));
        return r;
    }
    int32_t burst = AAudioStream_getFramesPerBurst(s);
    if (dir == MAP_OUTPUT && burst > 0) {
        int bursts = p->buffer_bursts < 1 ? 2 : (p->buffer_bursts > 8 ? 8 : p->buffer_bursts);
        AAudioStream_setBufferSizeInFrames(s, burst * bursts);
    }
    if (AAudioStream_getChannelCount(s) != p->channels || AAudioStream_getFormat(s) != AAUDIO_FORMAT_PCM_I16) {
        LOGW("stream came back with %d ch / format %d", AAudioStream_getChannelCount(s), AAudioStream_getFormat(s));
        AAudioStream_close(s);
        return AAUDIO_ERROR_INVALID_FORMAT;
    }
    atomic_store(&g_frames[dir], 0);
    g_stream[dir] = s;
    r = AAudioStream_requestStart(s);
    if (r != AAUDIO_OK) {
        LOGW("requestStart failed: %s", AAudio_convertResultToText(r));
        AAudioStream_close(s);
        g_stream[dir] = NULL;
        return r;
    }
    if (info) {
        info->rate = AAudioStream_getSampleRate(s);
        info->burst = burst;
        info->buffer = AAudioStream_getBufferSizeInFrames(s);
        info->mmap = p_is_mmap ? (p_is_mmap(s) ? 1 : 0) : 0;
    }
    return 0;
}

void map_close(enum map_dir dir)
{
    AAudioStream *s = g_stream[dir];
    if (!s)
        return;
    g_stream[dir] = NULL;
    AAudioStream_requestStop(s);
    AAudioStream_close(s);
}

int64_t map_frames_done(enum map_dir dir)
{
    return g_stream[dir] ? atomic_load(&g_frames[dir]) : -1;
}

const char *map_error_text(int err)
{
    return AAudio_convertResultToText(err);
}
