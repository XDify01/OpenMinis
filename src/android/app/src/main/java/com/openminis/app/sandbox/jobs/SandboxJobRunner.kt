package com.openminis.app.sandbox.jobs

import android.content.Context
import com.openminis.app.sandbox.ExecutionCoordinator
import com.openminis.app.sandbox.FreshProcessShell
import com.openminis.app.sandbox.SessionMounts

/**
 * [T-agent-bg-jobs] The production [BackgroundJobRegistry.Runner]: each job is
 * one fresh PRoot process, built exactly like a `shell_execute` command's
 * ([ExecutionCoordinator.runBackgroundJob]) - same mounts, environment,
 * seccomp mode, delete guard and process-budget admission - but owned by the
 * registry instead of a tool call, and invisible to the Stop button.
 *
 * Logs go to the session's offloads dir, `/var/minis/offloads/jobs/<id>.log`,
 * so the agent can file_read the whole thing.
 */
internal object SandboxJobRunner : BackgroundJobRegistry.Runner {

    const val GUEST_LOG_DIR = "/var/minis/offloads/jobs"

    /** Idempotent; call once after [ExecutionCoordinator.init]. */
    fun install(context: Context) {
        val filesDir = context.applicationContext.filesDir
        BackgroundJobRegistry.install(this) { fsSessionId, jobId ->
            BackgroundJobRegistry.LogLocation(
                hostFile = SessionMounts.sessionDir(filesDir, fsSessionId, "offloads").resolve("jobs/$jobId.log"),
                guestPath = "$GUEST_LOG_DIR/$jobId.log",
            )
        }
    }

    override fun start(spec: BackgroundJobRegistry.Spec, onLine: (String) -> Unit): BackgroundJobRegistry.Process =
        Job(spec, onLine)

    private class Job(
        private val spec: BackgroundJobRegistry.Spec,
        private val onLine: (String) -> Unit,
    ) : BackgroundJobRegistry.Process {
        @Volatile private var shell: FreshProcessShell? = null
        @Volatile private var stopped = false

        override suspend fun await(): Int = ExecutionCoordinator.runBackgroundJob(
            sessionId = spec.sessionId,
            fsSessionId = spec.fsSessionId,
            command = JobCommand.wrap(spec.command, spec.workdir),
            timeoutMs = spec.timeoutMs,
            onLine = onLine,
            isStopped = { stopped },
            onShell = { s ->
                // Published first, then checked: a stop() racing this sees
                // the shell, or this sees the stop - never neither.
                shell = s
                if (stopped) s.stop()
            },
        )

        override fun stop() {
            stopped = true
            shell?.stop()
        }
    }
}

/** [T-agent-bg-jobs] How a job's command line is built. Pure, for unit tests. */
object JobCommand {
    /**
     * Run [command] in [workdir] when one is given. A directory that does not
     * exist fails the job at once with a message, rather than silently running
     * the command somewhere else.
     */
    fun wrap(command: String, workdir: String?): String {
        val dir = workdir?.trim()?.ifEmpty { null } ?: return command
        return "cd ${shellQuote(dir)} || exit 1\n$command"
    }

    fun shellQuote(s: String): String = "'" + s.replace("'", "'\\''") + "'"
}
