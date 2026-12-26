package com.openminis.app.audio

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

class AudioSettingsTest {

    @Test fun envFileHasOnlyPlainKeyValueLines() {
        val text = AudioSessionEnv.render(AudioSettings(latency = AudioLatency.LOW, micEnabled = false, debugLog = true))
        val lines = text.lines().filter { it.isNotBlank() && !it.startsWith("#") }
        assertEquals(listOf("MINIS_AUDIO_LATENCY=low", "MINIS_AUDIO_MIC=0", "MINIS_AUDIO_DEBUG=1"), lines)
        // The guest script skips values with anything but [A-Za-z0-9._-].
        for (l in lines) assertTrue(l, l.substringAfter('=').matches(Regex("[A-Za-z0-9._-]+")))
    }

    @Test fun defaultsAreNormalLatencyWithMicrophone() {
        val d = AudioSettings()
        assertEquals(AudioLatency.NORMAL, d.latency)
        assertTrue(d.micEnabled)
        assertTrue(d.autostart)
        assertFalse(d.exclusive)
        assertEquals(AudioLatency.NORMAL, AudioLatency.fromId("nonsense"))
        assertEquals(MicMode.STANDARD, MicMode.fromId(null))
    }

    @Test fun whatRestartsWhat() {
        val a = AudioSettings()
        assertTrue(AudioSessionEnv.guestChanged(a, a.copy(latency = AudioLatency.SAFE)))
        assertTrue(AudioSessionEnv.hostChanged(a, a.copy(latency = AudioLatency.SAFE)))
        assertTrue(AudioSessionEnv.guestChanged(a, a.copy(micEnabled = false)))
        assertFalse(AudioSessionEnv.hostChanged(a, a.copy(micEnabled = false)))
        assertTrue(AudioSessionEnv.hostChanged(a, a.copy(exclusive = true)))
        assertFalse(AudioSessionEnv.guestChanged(a, a.copy(exclusive = true)))
        // The microphone preset is applied live, and autostart only matters at boot.
        assertFalse(AudioSessionEnv.guestChanged(a, a.copy(micMode = MicMode.VOICE_CALL)))
        assertFalse(AudioSessionEnv.hostChanged(a, a.copy(micMode = MicMode.VOICE_CALL)))
        assertFalse(AudioSessionEnv.guestChanged(a, a.copy(autostart = false)))
    }

    @Test fun latencyTableMatchesTheGuestScript() {
        // The default branch of the case is `*) MINIS_AUDIO_LATENCY=normal; QUANTUM=...`.
        val script = File("src/main/assets/default_mount/usr/local/bin/minis-audio").readText()
            .replace("*) MINIS_AUDIO_LATENCY=normal;", "normal)")
        for (l in AudioLatency.entries) {
            val line = Regex("""^\s*${l.id}\) QUANTUM=(\d+); MARGIN_MS=(\d+)""", RegexOption.MULTILINE).find(script)
            requireNotNull(line) { "no ${l.id} line in minis-audio" }
            assertEquals("quantum of ${l.id}", l.quantum, line.groupValues[1].toInt())
            assertEquals("margin of ${l.id}", l.marginMs, line.groupValues[2].toInt())
        }
    }

    @Test fun microphonePresetsMatchTheNativeEnum() {
        // map_input_preset in cpp/audio/audio_platform.h
        val header = File("src/main/cpp/audio/audio_platform.h").readText()
        fun value(name: String) = Regex("""$name = (\d+)""").find(header)!!.groupValues[1].toInt()
        assertEquals(value("MAP_PRESET_GENERIC"), MicMode.STANDARD.preset)
        assertEquals(value("MAP_PRESET_VOICE_COMM"), MicMode.VOICE_CALL.preset)
        assertEquals(value("MAP_PRESET_UNPROCESSED"), MicMode.RAW.preset)
    }

    @Test fun eventNumbersMatchTheNativeEnum() {
        val header = File("src/main/cpp/audio/audio_host.h").readText()
        fun value(name: String) = Regex("""$name = (\d+)""").find(header)!!.groupValues[1].toInt()
        assertEquals(value("MAH_EV_CLIENT_CONNECTED"), AudioHost.EV_CLIENT_CONNECTED)
        assertEquals(value("MAH_EV_CLIENT_GONE"), AudioHost.EV_CLIENT_GONE)
        assertEquals(value("MAH_EV_PLAYBACK_STARTED"), AudioHost.EV_PLAYBACK_STARTED)
        assertEquals(value("MAH_EV_PLAYBACK_STOPPED"), AudioHost.EV_PLAYBACK_STOPPED)
        assertEquals(value("MAH_EV_CAPTURE_WANTED"), AudioHost.EV_CAPTURE_WANTED)
        assertEquals(value("MAH_EV_CAPTURE_STARTED"), AudioHost.EV_CAPTURE_STARTED)
        assertEquals(value("MAH_EV_CAPTURE_STOPPED"), AudioHost.EV_CAPTURE_STOPPED)
        assertEquals(value("MAH_EV_OUTPUT_ERROR"), AudioHost.EV_OUTPUT_ERROR)
        assertEquals(value("MAH_EV_INPUT_ERROR"), AudioHost.EV_INPUT_ERROR)
    }
}
