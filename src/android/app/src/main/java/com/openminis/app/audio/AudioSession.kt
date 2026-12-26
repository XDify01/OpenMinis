package com.openminis.app.audio

import android.content.Context
import android.util.Log
import com.openminis.app.sandbox.PRootKernel
import com.openminis.app.sandbox.jobs.BackgroundJobRegistry
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import java.io.File

/**
 * Where the audio socket lives and how the guest sees it.
 *
 * Host: `<filesDir>/audio/` holds `pcm` (the socket) and `audio.env`
 * (settings for the guest script). Guest: the same directory is bound at
 * `/run/minis/audio`.
 */
object AudioMounts {
    const val GUEST_DIR = "/run/minis/audio"
    const val SOCKET_NAME = "pcm"
    /** Subdir of filesDir bound at [GUEST_DIR] in every shell ([com.openminis.app.sandbox.SessionMounts.RUNTIME_DIRS]). */
    const val HOST_SUBDIR = "audio"

    /** Sockets of the guest's sound server; set for every sandbox process (PRootKernel). */
    const val GUEST_RUNTIME_DIR = "/run/minis/xdg"
    const val PULSE_SERVER = "unix:$GUEST_RUNTIME_DIR/pulse/native"

    fun hostDir(context: Context): File = File(context.applicationContext.filesDir, HOST_SUBDIR)
    fun socket(context: Context): File = File(hostDir(context), SOCKET_NAME)
    fun audioEnv(context: Context): File = File(hostDir(context), "audio.env")

    /** Called from PRootKernel.boot: bind the directory for every guest process. */
    fun register(context: Context, rootfsDir: File) {
        val dir = hostDir(context)
        dir.mkdirs()
        dir.setReadable(true, true)
        dir.setWritable(true, true)
        dir.setExecutable(true, true)
        // PRoot drops a bind whose target does not exist in the rootfs
        File(rootfsDir, GUEST_DIR.removePrefix("/")).mkdirs()
        File(rootfsDir, GUEST_RUNTIME_DIR.removePrefix("/")).mkdirs()
        PRootKernel.addBindMount(GUEST_DIR, dir.absolutePath)
    }

    /** `minis-audio setup` has run in this rootfs. */
    fun guestSetUp(rootfsDir: File): Boolean = File(rootfsDir, "var/lib/minis-audio/setup.done").isFile
}

/**
 * The sandbox's sound server: the host listener ([AudioHost]) plus PipeWire,
 * WirePlumber, pipewire-pulse and minis-audio-bridge in the guest, which run
 * as one background job (`minis-audio run`) in their own job session, so
 * chats and their Stop button never touch it. It serves the desktop and
 * plain terminal or agent shells alike: every sandbox process has
 * PULSE_SERVER and PIPEWIRE_RUNTIME_DIR pointing at it.
 */
object AudioSession {
    private const val TAG = "AudioSession"
    const val JOB_SESSION = "__audio__"

    sealed interface State {
        data object Stopped : State
        data object Starting : State
        data class Running(val jobId: String) : State
        data class Failed(val message: String) : State
    }

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val _state = MutableStateFlow<State>(State.Stopped)
    val state: StateFlow<State> = _state.asStateFlow()

    @Volatile private var jobId: String? = null

    fun writeAudioEnv(context: Context, settings: AudioSettings) {
        val f = AudioMounts.audioEnv(context)
        f.parentFile?.mkdirs()
        runCatching { f.writeText(AudioSessionEnv.render(settings)) }
            .onFailure { Log.w(TAG, "could not write audio.env: ${it.message}") }
    }

    /** Start the host listener if needed. */
    @Synchronized
    fun ensureHost(context: Context, settings: AudioSettings = AudioSettingsStore.load(context)): Boolean {
        writeAudioEnv(context, settings)
        if (AudioHost.running.value) return true
        val dir = AudioMounts.hostDir(context)
        dir.mkdirs()
        PRootKernel.addBindMount(AudioMounts.GUEST_DIR, dir.absolutePath)
        return AudioHost.start(context, settings)
    }

    /** Start the guest sound server (idempotent). */
    fun start(context: Context): State {
        val current = _state.value
        if (current is State.Running || current is State.Starting) return current
        val app = context.applicationContext
        val settings = AudioSettingsStore.load(app)
        if (!ensureHost(app, settings)) {
            return State.Failed("the audio host could not start").also { _state.value = it }
        }
        _state.value = State.Starting
        val outcome = BackgroundJobRegistry.start(
            sessionId = JOB_SESSION,
            fsSessionId = JOB_SESSION,
            // 2>&1: debug builds keep a job's stderr apart (it goes to logcat
            // only), and the script's own error messages are on stderr.
            command = "exec /usr/local/bin/minis-audio run 2>&1",
            workdir = null,
            timeoutMs = BackgroundJobRegistry.MAX_TIMEOUT_MS,
        )
        val next = when (outcome) {
            is BackgroundJobRegistry.StartOutcome.Started -> {
                jobId = outcome.job.id
                watch(outcome.job.id)
                State.Running(outcome.job.id)
            }
            is BackgroundJobRegistry.StartOutcome.Failed -> State.Failed(outcome.reason)
            is BackgroundJobRegistry.StartOutcome.SessionLimit -> State.Failed("the sound server is already running")
            is BackgroundJobRegistry.StartOutcome.GlobalLimit ->
                State.Failed("too many background jobs are running (${outcome.running})")
            BackgroundJobRegistry.StartOutcome.NoRunner -> State.Failed("the sandbox is not ready yet")
        }
        _state.value = next
        return next
    }

    private fun watch(id: String) {
        scope.launch {
            while (true) {
                delay(1000)
                val job = (BackgroundJobRegistry.find(JOB_SESSION, id) as? BackgroundJobRegistry.Lookup.Found)?.job
                if (job == null || job.state != BackgroundJobRegistry.State.RUNNING) {
                    if (jobId == id) {
                        jobId = null
                        val code = job?.exitCode
                        _state.value = if (job == null || job.state == BackgroundJobRegistry.State.KILLED || code == 0) {
                            State.Stopped
                        } else {
                            State.Failed("the sound server exited with code $code; see minis-audio logs")
                        }
                    }
                    return@launch
                }
            }
        }
    }

    /** Stop the guest sound server; the host keeps listening (cheap) for a quick restart. */
    fun stop(context: Context, then: (() -> Unit)? = null) {
        val id = jobId
        scope.launch {
            if (id != null) {
                runCatching { BackgroundJobRegistry.kill(JOB_SESSION, id) }
                // Let the job's trap stop PipeWire before anything starts again.
                var waited = 0
                while (waited < 50) {
                    val job = (BackgroundJobRegistry.find(JOB_SESSION, id) as? BackgroundJobRegistry.Lookup.Found)?.job
                    if (job == null || job.state != BackgroundJobRegistry.State.RUNNING) break
                    delay(100)
                    waited++
                }
            }
            jobId = null
            _state.value = State.Stopped
            then?.invoke()
        }
    }

    fun restart(context: Context) {
        val app = context.applicationContext
        stop(app) { start(app) }
    }

    /** At sandbox boot: start when the user wants it and the guest side is installed. */
    fun autostart(context: Context, rootfsDir: File) {
        val app = context.applicationContext
        val settings = AudioSettingsStore.load(app)
        if (!settings.autostart || !AudioMounts.guestSetUp(rootfsDir)) return
        scope.launch {
            // The job runner and the offload server come up with the boot; give
            // the first shell a moment so the two do not compete.
            delay(1500)
            for (attempt in 1..5) {
                val st = start(app)
                if (st !is State.Failed || !st.message.contains("not ready")) {
                    Log.i(TAG, "autostart: $st")
                    return@launch
                }
                delay(2000L * attempt)
            }
        }
    }

    /** Apply changed settings: rewrite audio.env and restart what needs it. */
    fun apply(context: Context, old: AudioSettings, new: AudioSettings) {
        val app = context.applicationContext
        AudioSettingsStore.save(app, new)
        writeAudioEnv(app, new)
        if (old.micMode != new.micMode) AudioHost.setInputPreset(new.micMode.preset)
        val hostRestart = AudioHost.running.value && AudioSessionEnv.hostChanged(old, new)
        if (hostRestart) {
            AudioHost.stop()
            AudioHost.start(app, new)
        }
        if (AudioSessionEnv.guestChanged(old, new) && _state.value is State.Running) restart(app)
    }

    /** The last lines the sound server printed. */
    fun recentOutput(lines: Int = 200): String {
        val id = jobId ?: BackgroundJobRegistry.list(JOB_SESSION).firstOrNull()?.id ?: return ""
        return when (val o = BackgroundJobRegistry.output(JOB_SESSION, id, lines)) {
            is BackgroundJobRegistry.OutputOutcome.Output -> o.tail.text
            else -> ""
        }
    }
}
