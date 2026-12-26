package com.openminis.app.audio

import android.content.Context

/**
 * How much buffering the sandbox audio uses. [quantum] is the guest graph's
 * period at 48 kHz (written to PipeWire's config by `minis-audio run`),
 * [marginMs] the extra buffer on top of it at both ends, [bursts] the AAudio
 * output buffer in device bursts. The guest script has the same table.
 */
enum class AudioLatency(val id: String, val quantum: Int, val marginMs: Int, val bursts: Int) {
    LOW("low", 256, 5, 2),
    NORMAL("normal", 512, 10, 2),
    SAFE("safe", 1024, 30, 4);

    /** Rough end-to-end playback latency in ms: guest period + host buffer + device buffer. */
    fun estimateMs(burstFrames: Int = 192): Int {
        val frames = quantum + quantum * 1.5 + 2 * burstFrames + marginMs * 48 + bursts * burstFrames
        return (frames / 48.0).toInt()
    }

    companion object {
        fun fromId(id: String?): AudioLatency = entries.firstOrNull { it.id == id } ?: NORMAL
    }
}

/** AAudio input presets for the microphone (values match map_input_preset in audio_platform.h). */
enum class MicMode(val id: String, val preset: Int) {
    STANDARD("standard", 0),
    VOICE_CALL("voice", 1),
    RAW("raw", 2);

    companion object {
        fun fromId(id: String?): MicMode = entries.firstOrNull { it.id == id } ?: STANDARD
    }
}

data class AudioSettings(
    /** Start the sound server when the sandbox boots (only once `minis-audio setup` has run). */
    val autostart: Boolean = true,
    val latency: AudioLatency = AudioLatency.NORMAL,
    /** Offer an "Android microphone" node to the guest at all. */
    val micEnabled: Boolean = true,
    val micMode: MicMode = MicMode.STANDARD,
    /** Ask for an exclusive (MMAP) output stream: lowest latency, other apps' sound is blocked meanwhile. */
    val exclusive: Boolean = false,
    val debugLog: Boolean = false,
)

object AudioSettingsStore {
    private const val PREFS = "minis_audio"

    fun load(context: Context): AudioSettings {
        val p = context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        val d = AudioSettings()
        return AudioSettings(
            autostart = p.getBoolean("autostart", d.autostart),
            latency = AudioLatency.fromId(p.getString("latency", d.latency.id)),
            micEnabled = p.getBoolean("mic", d.micEnabled),
            micMode = MicMode.fromId(p.getString("mic_mode", d.micMode.id)),
            exclusive = p.getBoolean("exclusive", d.exclusive),
            debugLog = p.getBoolean("debug_log", d.debugLog),
        )
    }

    fun save(context: Context, s: AudioSettings) {
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .putBoolean("autostart", s.autostart)
            .putString("latency", s.latency.id)
            .putBoolean("mic", s.micEnabled)
            .putString("mic_mode", s.micMode.id)
            .putBoolean("exclusive", s.exclusive)
            .putBoolean("debug_log", s.debugLog)
            .apply()
    }
}

/**
 * The file the guest's `minis-audio run` reads (`/run/minis/audio/audio.env`):
 * plain KEY=VALUE lines, values without quotes or spaces.
 */
object AudioSessionEnv {
    fun render(s: AudioSettings): String = buildString {
        appendLine("# Written by the OpenMinis app; read by minis-audio run.")
        appendLine("MINIS_AUDIO_LATENCY=${s.latency.id}")
        appendLine("MINIS_AUDIO_MIC=${if (s.micEnabled) 1 else 0}")
        appendLine("MINIS_AUDIO_DEBUG=${if (s.debugLog) 1 else 0}")
    }

    /** Settings that only the guest reads: changing one restarts the guest server. */
    fun guestChanged(a: AudioSettings, b: AudioSettings): Boolean =
        a.latency != b.latency || a.micEnabled != b.micEnabled || a.debugLog != b.debugLog

    /** Settings the host takes at start: changing one restarts the host listener. */
    fun hostChanged(a: AudioSettings, b: AudioSettings): Boolean =
        a.latency != b.latency || a.exclusive != b.exclusive || a.debugLog != b.debugLog
}
