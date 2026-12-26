/*
 * audio_jni.c - JNI for com.openminis.app.audio.AudioHost (a Kotlin object).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "audio_host.h"

#include <jni.h>
#include <string.h>

#define FN(name) Java_com_openminis_app_audio_AudioHost_##name

JNIEXPORT jint JNICALL FN(nativeStart)(JNIEnv *env, jobject self, jstring socket, jint margin_ms, jint buffer_bursts,
                                       jint input_preset, jboolean exclusive, jboolean mic_allowed, jboolean debug)
{
    struct mah_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    const char *path = (*env)->GetStringUTFChars(env, socket, NULL);
    if (!path)
        return -12;
    strncpy(cfg.socket_path, path, sizeof(cfg.socket_path) - 1);
    (*env)->ReleaseStringUTFChars(env, socket, path);
    cfg.margin_ms = margin_ms;
    cfg.buffer_bursts = buffer_bursts;
    cfg.input_preset = input_preset;
    cfg.exclusive = exclusive ? 1 : 0;
    cfg.mic_allowed = mic_allowed ? 1 : 0;
    cfg.debug = debug ? 1 : 0;
    return mah_start(&cfg);
}

JNIEXPORT void JNICALL FN(nativeStop)(JNIEnv *env, jobject self)
{
    mah_stop();
}

JNIEXPORT jboolean JNICALL FN(nativeRunning)(JNIEnv *env, jobject self)
{
    return mah_running() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL FN(nativeSetMicAllowed)(JNIEnv *env, jobject self, jboolean allowed)
{
    mah_set_mic_allowed(allowed ? 1 : 0);
}

JNIEXPORT void JNICALL FN(nativeSetInputPreset)(JNIEnv *env, jobject self, jint preset)
{
    mah_set_input_preset(preset);
}

/* Returns (event << 32) | (arg & 0xffffffff); event 0 on timeout. */
JNIEXPORT jlong JNICALL FN(nativePollEvent)(JNIEnv *env, jobject self, jint timeout_ms)
{
    int32_t arg = 0;
    int ev = mah_poll_event(timeout_ms, &arg);
    return ((jlong)ev << 32) | ((jlong)arg & 0xffffffffLL);
}

JNIEXPORT jstring JNICALL FN(nativeStats)(JNIEnv *env, jobject self)
{
    char buf[1536];
    mah_stats_json(buf, sizeof(buf));
    return (*env)->NewStringUTF(env, buf);
}
