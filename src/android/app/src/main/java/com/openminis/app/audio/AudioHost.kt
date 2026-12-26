package com.openminis.app.audio

import android.content.Context
import android.util.Log
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * The app end of the sandbox audio (libminis_audio.so, see
 * cpp/audio/audio_host.h): listens on `<filesDir>/audio/pcm` for the guest's
 * minis-audio-bridge, plays its sound with AAudio and records the
 * microphone while the guest records. Events from the native side come in
 * on a thread of its own.
 */
object AudioHost {
    private const val TAG = "AudioHost"

    // Values of enum mah_event in audio_host.h
    const val EV_CLIENT_CONNECTED = 1
    const val EV_CLIENT_GONE = 2
    const val EV_PLAYBACK_STARTED = 3
    const val EV_PLAYBACK_STOPPED = 4
    const val EV_CAPTURE_WANTED = 5
    const val EV_CAPTURE_STARTED = 6
    const val EV_CAPTURE_STOPPED = 7
    const val EV_OUTPUT_ERROR = 8
    const val EV_INPUT_ERROR = 9

    private val _running = MutableStateFlow(false)
    val running: StateFlow<Boolean> = _running.asStateFlow()
    private val _connected = MutableStateFlow(false)
    /** The guest's bridge is connected. */
    val connected: StateFlow<Boolean> = _connected.asStateFlow()
    private val _playing = MutableStateFlow(false)
    val playing: StateFlow<Boolean> = _playing.asStateFlow()
    private val _capturing = MutableStateFlow(false)
    val capturing: StateFlow<Boolean> = _capturing.asStateFlow()
    private val _lastError = MutableStateFlow<String?>(null)
    val lastError: StateFlow<String?> = _lastError.asStateFlow()

    @Volatile private var libLoaded: Boolean? = null
    @Volatile private var eventThread: Thread? = null

    private fun loadLib(): Boolean {
        libLoaded?.let { return it }
        val ok = try {
            System.loadLibrary("minis_audio")
            true
        } catch (t: Throwable) {
            Log.e(TAG, "libminis_audio not available: ${t.message}")
            false
        }
        libLoaded = ok
        return ok
    }

    /** Start listening (idempotent). Returns false if the library or the socket failed. */
    @Synchronized
    fun start(context: Context, settings: AudioSettings): Boolean {
        if (_running.value) return true
        if (!loadLib()) return false
        val app = context.applicationContext
        val socket = AudioMounts.socket(app)
        socket.parentFile?.mkdirs()
        val r = nativeStart(
            socket.absolutePath,
            settings.latency.marginMs,
            settings.latency.bursts,
            settings.micMode.preset,
            settings.exclusive,
            AudioMic.granted(app),
            settings.debugLog,
        )
        if (r != 0) {
            _lastError.value = "could not listen on ${socket.name} (error $r)"
            Log.e(TAG, "nativeStart failed: $r")
            return false
        }
        _lastError.value = null
        _running.value = true
        val t = Thread({ eventLoop(app) }, "MinisAudioEvents").apply { isDaemon = true }
        eventThread = t
        t.start()
        return true
    }

    @Synchronized
    fun stop() {
        if (!_running.value) return
        _running.value = false
        nativeStop()
        eventThread?.join(1500)
        eventThread = null
        _connected.value = false
        _playing.value = false
        _capturing.value = false
    }

    fun setMicAllowed(allowed: Boolean) {
        if (_running.value) nativeSetMicAllowed(allowed)
    }

    fun setInputPreset(preset: Int) {
        if (_running.value) nativeSetInputPreset(preset)
    }

    /** Counters and state as a JSON object. */
    fun stats(): String = if (libLoaded == true) nativeStats() else "{\"running\":false}"

    private fun eventLoop(app: Context) {
        while (_running.value) {
            val packed = nativePollEvent(500)
            val ev = (packed ushr 32).toInt()
            val arg = packed.toInt()
            if (ev == 0) continue
            when (ev) {
                EV_CLIENT_CONNECTED -> _connected.value = true
                EV_CLIENT_GONE -> _connected.value = false
                EV_PLAYBACK_STARTED -> _playing.value = true
                EV_PLAYBACK_STOPPED -> _playing.value = false
                EV_CAPTURE_WANTED -> AudioMic.onCaptureWanted(app)
                EV_CAPTURE_STARTED -> _capturing.value = true
                EV_CAPTURE_STOPPED -> _capturing.value = false
                EV_OUTPUT_ERROR -> {
                    _lastError.value = "audio output error $arg"
                    Log.w(TAG, "output error $arg (the host reopens the stream)")
                }
                EV_INPUT_ERROR -> {
                    _lastError.value = "microphone error $arg"
                    Log.w(TAG, "input error $arg")
                }
            }
            if (ev == EV_PLAYBACK_STARTED || ev == EV_PLAYBACK_STOPPED ||
                ev == EV_CAPTURE_STARTED || ev == EV_CAPTURE_STOPPED
            ) {
                AudioForegroundService.update(app, _playing.value, _capturing.value)
            }
        }
    }

    private external fun nativeStart(
        socket: String,
        marginMs: Int,
        bufferBursts: Int,
        inputPreset: Int,
        exclusive: Boolean,
        micAllowed: Boolean,
        debug: Boolean,
    ): Int
    private external fun nativeStop()
    private external fun nativeRunning(): Boolean
    private external fun nativeSetMicAllowed(allowed: Boolean)
    private external fun nativeSetInputPreset(preset: Int)
    private external fun nativePollEvent(timeoutMs: Int): Long
    private external fun nativeStats(): String
}
