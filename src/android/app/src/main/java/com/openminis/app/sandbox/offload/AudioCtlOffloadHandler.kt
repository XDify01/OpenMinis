package com.openminis.app.sandbox.offload

import android.content.Context
import com.openminis.app.audio.AudioHost
import com.openminis.app.audio.AudioMic
import com.openminis.app.audio.AudioMounts
import com.openminis.app.audio.AudioSession
import com.openminis.app.audio.AudioSettingsStore
import com.openminis.app.sandbox.NativeOffloadHandler
import com.openminis.app.sandbox.NativeOffloadRequest
import com.openminis.app.sandbox.NativeOffloadResult
import org.json.JSONObject

/**
 * `minis-audio-ctl` - the host side of `minis-audio` in the guest: start or
 * stop the sandbox's sound server and report its state. Starting runs
 * `minis-audio run` as a background job owned by the app, so the server
 * outlives the shell that asked for it.
 */
class AudioCtlOffloadHandler(private val context: Context) : NativeOffloadHandler {
    override fun handle(request: NativeOffloadRequest): NativeOffloadResult {
        val args = OffloadArgs(request.argv.drop(1))
        if (args.hasFlag("h", "help")) return NativeOffloadResult(0, HELP)
        val app = context.applicationContext
        return when (val sub = args.positional.firstOrNull() ?: "status") {
            "status" -> ok(status())
            "start" -> {
                val st = AudioSession.start(app)
                val o = status().put("started", st is AudioSession.State.Running)
                if (st is AudioSession.State.Failed) o.put("error", st.message)
                ok(o)
            }
            "stop" -> {
                AudioSession.stop(app)
                ok(status().put("stopping", true))
            }
            "restart" -> {
                AudioSession.restart(app)
                ok(status().put("restarting", true))
            }
            "host" -> ok(status().put("host_started", AudioSession.ensureHost(app)))
            "mic" -> {
                if (AudioMic.granted(app)) {
                    AudioMic.refresh(app)
                    ok(status().put("microphone", "allowed"))
                } else {
                    AudioMic.request(app)
                    ok(
                        status().put("microphone", "asking")
                            .put("hint", "Android shows the permission dialog while OpenMinis is on screen."),
                    )
                }
            }
            "logs" -> NativeOffloadResult(0, AudioSession.recentOutput(400) + "\n")
            "stats" -> NativeOffloadResult(0, JSONObject(AudioHost.stats()).toString(2) + "\n")
            else -> NativeOffloadResult(2, "minis-audio-ctl: unknown subcommand '$sub'\n$HELP")
        }
    }

    private fun status(): JSONObject {
        val st = AudioSession.state.value
        val settings = AudioSettingsStore.load(context)
        val o = JSONObject()
            .put("host_running", AudioHost.running.value)
            .put("bridge_connected", AudioHost.connected.value)
            .put("playing", AudioHost.playing.value)
            .put("recording", AudioHost.capturing.value)
            .put("microphone_permission", AudioMic.granted(context))
            .put("latency", settings.latency.id)
            .put("socket", AudioMounts.GUEST_DIR + "/" + AudioMounts.SOCKET_NAME)
            .put(
                "server",
                when (st) {
                    AudioSession.State.Stopped -> "stopped"
                    AudioSession.State.Starting -> "starting"
                    is AudioSession.State.Running -> "running"
                    is AudioSession.State.Failed -> "failed"
                },
            )
        if (st is AudioSession.State.Failed) o.put("error", st.message)
        AudioHost.lastError.value?.let { o.put("last_error", it) }
        return o
    }

    private fun ok(json: JSONObject) = NativeOffloadResult(0, json.toString(2) + "\n")

    companion object {
        private const val HELP = """minis-audio-ctl — control the sandbox's sound server (host side)

Usage:
  minis-audio-ctl [status]   JSON: server, host_running, bridge_connected, playing, recording
  minis-audio-ctl start      start the sound server (minis-audio run) as an app-owned job
  minis-audio-ctl stop       stop it
  minis-audio-ctl restart    stop it, then start it again (picks up new settings)
  minis-audio-ctl host       start only the app's audio listener
  minis-audio-ctl mic        ask Android for the microphone permission now
  minis-audio-ctl logs       last output of the sound server
  minis-audio-ctl stats      counters of the app's audio side (buffer, underruns, latency)

Normally used through minis-audio in the guest.
"""
    }
}
