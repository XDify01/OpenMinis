package com.openminis.app.display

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
 * Where the host socket lives and how the guest sees it.
 *
 * Host: `<filesDir>/display/` holds `wayland-host` (the socket), `session.env`
 * (settings for the guest script) and, written by the guest, `keymap.xkb`.
 * Guest: the same directory is bound at `/run/minis/display`.
 */
object DisplayMounts {
    const val GUEST_DIR = "/run/minis/display"
    const val SOCKET_NAME = "wayland-host"
    /** Subdir of filesDir bound at [GUEST_DIR] in every shell ([com.openminis.app.sandbox.SessionMounts.RUNTIME_DIRS]). */
    const val HOST_SUBDIR = "display"

    fun hostDir(context: Context): File = File(context.applicationContext.filesDir, HOST_SUBDIR)
    fun socket(context: Context): File = File(hostDir(context), SOCKET_NAME)
    fun keymap(context: Context): File = File(hostDir(context), "keymap.xkb")
    fun sessionEnv(context: Context): File = File(hostDir(context), "session.env")

    /**
     * Called from PRootKernel.boot: prepare both ends of the bind. Shells get
     * the bind itself from SessionMounts; the global table entry serves the
     * one-shot commands and host-side path resolution.
     */
    fun register(context: Context, rootfsDir: File) {
        val dir = hostDir(context)
        dir.mkdirs()
        dir.setReadable(true, true)
        dir.setWritable(true, true)
        dir.setExecutable(true, true)
        // PRoot drops a bind whose target does not exist in the rootfs
        File(rootfsDir, GUEST_DIR.removePrefix("/")).mkdirs()
        PRootKernel.addBindMount(GUEST_DIR, dir.absolutePath)
    }
}

/**
 * The display session: the host server plus the nested guest compositor,
 * which runs as a background job (`minis-display run`) in its own job
 * session so chats and their Stop button never touch it.
 */
object DisplaySession {
    private const val TAG = "DisplaySession"
    const val JOB_SESSION = "__display__"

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

    /** Start the host server if needed. Returns false if it could not listen. */
    @Synchronized
    fun ensureHost(context: Context, settings: DisplaySettings = DisplaySettingsStore.load(context)): Boolean {
        if (WaylandHost.running.value) return true
        val dir = DisplayMounts.hostDir(context)
        dir.mkdirs()
        val keymap = DisplayMounts.keymap(context)
        return WaylandHost.start(
            socketPath = DisplayMounts.socket(context).absolutePath,
            keymapPath = keymap.absolutePath,
            flags = settings.nativeFlags(),
            logLevel = if (settings.debugLog) WaylandHost.LOG_DEBUG else WaylandHost.LOG_INFO,
        )
    }

    fun writeSessionEnv(context: Context, settings: DisplaySettings, densityDpi: Int, outputs: Int) {
        val text = DisplaySessionEnv.render(settings, settings.effectiveGuestScale120(densityDpi), outputs)
        runCatching { DisplayMounts.sessionEnv(context).writeText(text) }
            .onFailure { Log.w(TAG, "could not write session.env: ${it.message}") }
    }

    /**
     * Start the guest compositor (idempotent). [onLine] receives its output
     * lines, for the log view.
     */
    fun startCompositor(context: Context, densityDpi: Int, outputs: Int = 1): State {
        val current = _state.value
        if (current is State.Running || current is State.Starting) return current
        val settings = DisplaySettingsStore.load(context)
        if (!ensureHost(context, settings)) {
            return State.Failed("the display server could not start").also { _state.value = it }
        }
        writeSessionEnv(context, settings, densityDpi, outputs)
        _state.value = State.Starting
        DisplayForegroundService.start(context)
        val outcome = BackgroundJobRegistry.start(
            sessionId = JOB_SESSION,
            fsSessionId = JOB_SESSION,
            // 2>&1: debug builds keep a job's stderr apart (it goes to logcat
            // only), and the script's own error messages are on stderr.
            command = "exec /usr/local/bin/minis-display run 2>&1",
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
            is BackgroundJobRegistry.StartOutcome.SessionLimit -> State.Failed("a display session is already running")
            is BackgroundJobRegistry.StartOutcome.GlobalLimit ->
                State.Failed("too many background jobs are running (${outcome.running})")
            BackgroundJobRegistry.StartOutcome.NoRunner -> State.Failed("the sandbox is not ready yet")
        }
        _state.value = next
        if (next is State.Failed) DisplayForegroundService.stop(context)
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
                            State.Failed(failureMessage(code, recentOutput(80)))
                        }
                    }
                    return@launch
                }
            }
        }
    }

    /** The last lines the guest compositor printed. */
    fun recentOutput(lines: Int = 200): String {
        val id = jobId ?: lastJobId() ?: return ""
        return when (val o = BackgroundJobRegistry.output(JOB_SESSION, id, lines)) {
            is BackgroundJobRegistry.OutputOutcome.Output -> o.tail.text
            else -> ""
        }
    }

    // list() is newest first
    private fun lastJobId(): String? = BackgroundJobRegistry.list(JOB_SESSION).firstOrNull()?.id

    /**
     * What the screen says when the job failed: the exit code and the guest
     * script's own last message (its `minis-display: ...` lines), so a failed
     * start explains itself without a terminal.
     */
    internal fun failureMessage(code: Int?, output: String): String {
        val reason = output.lineSequence()
            .map { it.trim() }
            .lastOrNull { it.startsWith("minis-display: ") && !it.startsWith("minis-display: compositor exited") }
            ?.removePrefix("minis-display: ")
        return buildString {
            append("the guest compositor exited with code ").append(code)
            if (reason != null) append(": ").append(reason)
            append("; see minis-display logs")
        }
    }

    /** Stop the guest compositor; the host server keeps running for a quick restart. */
    fun stopCompositor(context: Context) {
        val id = jobId
        scope.launch {
            if (id != null) runCatching { BackgroundJobRegistry.kill(JOB_SESSION, id) }
            jobId = null
            _state.value = State.Stopped
            DisplayForegroundService.stop(context)
        }
    }

    /** Stop everything (host server too). */
    fun shutdown(context: Context) {
        stopCompositor(context)
        WaylandHost.stop()
    }
}
