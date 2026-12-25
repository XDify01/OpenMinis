// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.jobs

import java.io.File
import java.util.UUID
import java.util.concurrent.ConcurrentHashMap
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull

/**
 * [T-agent-bg-jobs] Background jobs for agents: a long command runs detached
 * from the tool call that started it, so a 20-minute build or a dev server no
 * longer holds the agent's turn the way a blocking `shell_execute` does. The
 * agent polls it, waits on it with a timeout, or kills it, across as many
 * turns as it likes.
 *
 * This object is the BOOKKEEPING: ids, per-session isolation, caps, states,
 * output buffers and the completion notes. It never creates a process itself.
 * A [Runner] installed once at startup does that ([SandboxJobRunner] in the
 * app: one fresh PRoot process per job, the same mechanism `shell_execute`
 * uses), and unit tests install a fake.
 *
 * Lifetime and isolation:
 *  - Records live in memory for the app process. An app restart loses them,
 *    legitimately: the processes died with it.
 *  - Every lookup is scoped to the caller's session id. A job of another
 *    session reads exactly like one that does not exist.
 *  - The Stop button does not reach jobs: they were started on purpose to
 *    outlive a turn. They end on their own, on `kill`, on their timeout, or
 *    when the session itself ends ([sessionDidTerminate], called from
 *    ExecutionCoordinator.sessionDidTerminate).
 *  - At most [MAX_RUNNING_PER_SESSION] run per session and
 *    [MAX_RUNNING_TOTAL] in the whole app: every job is a PRoot process tree,
 *    and Android kills an app's processes past its phantom-process limit.
 *    Finished jobs are kept as history, [MAX_HISTORY_PER_SESSION] per session.
 *
 * Shape of the API follows OpenMinis-Linux's JobRegistry (start / list /
 * output / kill, outcomes as sealed types, unique id prefixes), without its
 * in-shell `setsid` spawning, stdin FIFOs or shell-lost reconciliation, none
 * of which this fork's fresh-process shell needs.
 */
object BackgroundJobRegistry {

    const val MAX_RUNNING_PER_SESSION = 4
    const val MAX_RUNNING_TOTAL = 8
    const val MAX_HISTORY_PER_SESSION = 20

    const val DEFAULT_TIMEOUT_MS = 4L * 60 * 60 * 1000
    const val MAX_TIMEOUT_MS = 24L * 60 * 60 * 1000
    const val MIN_TIMEOUT_MS = 10_000L

    const val DEFAULT_TAIL_LINES = 100
    const val MAX_TAIL_LINES = 2_000

    const val DEFAULT_WAIT_MS = 60_000L
    const val MAX_WAIT_MS = 30L * 60 * 1000

    /**
     * Shortest prefix accepted as a job reference (ids are `job_` + 8 hex), the
     * same floor OpenMinis-Linux uses: `job_` alone names a job only when the
     * session has exactly one.
     */
    const val MIN_PREFIX = 4

    /** How long [kill] watches for the process to go after stopping it. */
    internal const val KILL_SETTLE_MS = 3_000L

    enum class State { RUNNING, COMPLETED, FAILED, KILLED, TIMED_OUT }

    /** What a [Runner] is asked to run. */
    data class Spec(
        val jobId: String,
        /** The dispatching session: jobs are keyed and stopped by it. */
        val sessionId: String,
        /** The session whose `/var/minis` dirs are mounted (a helper's parent). */
        val fsSessionId: String,
        val command: String,
        val workdir: String?,
        val timeoutMs: Long,
    )

    /** Starts a process for a job. Must not block for long: spawning happens in [Process.await]. */
    fun interface Runner {
        fun start(spec: Spec, onLine: (String) -> Unit): Process
    }

    interface Process {
        /** Run to completion and return the command's exit code. */
        suspend fun await(): Int

        /** Kill the process tree; safe before [await] started and after it ended. */
        fun stop()
    }

    /** Where a job's full log goes: the host file and the path the guest sees. */
    data class LogLocation(val hostFile: File, val guestPath: String)

    /** Immutable view of one job, for the tool layer. */
    data class Snapshot(
        val id: String,
        val command: String,
        val workdir: String?,
        val startedAtMs: Long,
        val endedAtMs: Long?,
        val state: State,
        val exitCode: Int?,
        val outputLines: Long,
        val logPath: String?,
        val timeoutMs: Long,
    )

    sealed interface StartOutcome {
        data class Started(val job: Snapshot) : StartOutcome
        data class SessionLimit(val running: Int) : StartOutcome
        data class GlobalLimit(val running: Int) : StartOutcome
        object NoRunner : StartOutcome
        data class Failed(val reason: String) : StartOutcome
    }

    sealed interface Lookup {
        data class Found(val job: Snapshot) : Lookup
        data class Ambiguous(val ids: List<String>) : Lookup
        object NotFound : Lookup
    }

    sealed interface OutputOutcome {
        data class Output(val job: Snapshot, val tail: JobOutputBuffer.Tail) : OutputOutcome
        data class Ambiguous(val ids: List<String>) : OutputOutcome
        object NotFound : OutputOutcome
    }

    sealed interface WaitOutcome {
        /** [finished] false: the wait ran out and the job is still RUNNING. */
        data class Done(val job: Snapshot, val tail: JobOutputBuffer.Tail, val finished: Boolean) : WaitOutcome
        data class Ambiguous(val ids: List<String>) : WaitOutcome
        object NotFound : WaitOutcome
    }

    sealed interface KillOutcome {
        data class Killed(val job: Snapshot) : KillOutcome
        /** Idempotent: the job had already ended. */
        data class AlreadyFinished(val job: Snapshot) : KillOutcome
        /** Stop was sent but the process had not gone within the settle window. */
        data class Signalled(val job: Snapshot) : KillOutcome
        data class Ambiguous(val ids: List<String>) : KillOutcome
        object NotFound : KillOutcome
    }

    private class Record(
        val id: String,
        val key: String,
        val command: String,
        val workdir: String?,
        val startedAtMs: Long,
        val timeoutMs: Long,
        val buffer: JobOutputBuffer,
        val log: LogLocation?,
    ) {
        @Volatile var process: Process? = null
        @Volatile var state: State = State.RUNNING
        @Volatile var exitCode: Int? = null
        @Volatile var endedAtMs: Long? = null
        @Volatile var killRequested = false

        /** The agent has seen this job in a terminal state (no completion note owed). */
        @Volatile var reported = false
        val done = CompletableDeferred<Unit>()

        fun snapshot() = Snapshot(
            id = id,
            command = command,
            workdir = workdir,
            startedAtMs = startedAtMs,
            endedAtMs = endedAtMs,
            state = state,
            exitCode = exitCode,
            outputLines = buffer.totalLines,
            logPath = log?.guestPath,
            timeoutMs = timeoutMs,
        )
    }

    @Volatile
    private var runner: Runner? = null

    /** Where logs are written; null keeps output in memory only. Installed with the runner. */
    @Volatile
    private var logLocator: ((fsSessionId: String, jobId: String) -> LogLocation?)? = null

    /** Wall clock, swapped in tests. */
    @Volatile
    internal var clock: () -> Long = { System.currentTimeMillis() }

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val sessions = ConcurrentHashMap<String, MutableList<Record>>()
    private val lock = Any()

    /** Ids ever issued, so a trimmed job's id is never handed out again. */
    private val usedIds = ConcurrentHashMap.newKeySet<String>()

    /** Wire the process factory and the log location; called once from MinisApp. */
    fun install(runner: Runner, logLocator: ((String, String) -> LogLocation?)? = null) {
        this.runner = runner
        this.logLocator = logLocator
    }

    private fun key(sessionId: String) = sessionId.ifBlank { "__default__" }

    // ---------------------------------------------------------------- start

    fun start(
        sessionId: String,
        fsSessionId: String,
        command: String,
        workdir: String?,
        timeoutMs: Long = DEFAULT_TIMEOUT_MS,
    ): StartOutcome {
        val run = runner ?: return StartOutcome.NoRunner
        val cmd = command.trim()
        if (cmd.isEmpty()) return StartOutcome.Failed("command is empty")
        val k = key(sessionId)
        val dir = workdir?.trim()?.ifEmpty { null }
        val timeout = clampTimeout(timeoutMs)
        val record = synchronized(lock) {
            val mine = sessions[k].orEmpty().count { it.state == State.RUNNING }
            if (mine >= MAX_RUNNING_PER_SESSION) return StartOutcome.SessionLimit(mine)
            val all = sessions.values.sumOf { list -> list.count { it.state == State.RUNNING } }
            if (all >= MAX_RUNNING_TOTAL) return StartOutcome.GlobalLimit(all)
            val id = newId()
            val log = runCatching { logLocator?.invoke(fsSessionId.ifBlank { k }, id) }.getOrNull()
            val rec = Record(
                id = id,
                key = k,
                command = cmd,
                workdir = dir,
                startedAtMs = clock(),
                timeoutMs = timeout,
                buffer = JobOutputBuffer(spillFile = log?.hostFile),
                log = log,
            )
            val list = sessions.getOrPut(k) { mutableListOf() }
            list.add(rec)
            trimHistory(list)
            rec
        }
        val spec = Spec(record.id, k, fsSessionId.ifBlank { k }, cmd, dir, timeout)
        val process = try {
            run.start(spec) { line -> record.buffer.appendLine(line) }
        } catch (t: Throwable) {
            finish(record, -1, reason = "failed to start: ${t.message ?: t.javaClass.simpleName}")
            return StartOutcome.Failed(t.message ?: t.javaClass.simpleName)
        }
        record.process = process
        scope.launch {
            val code = try {
                process.await()
            } catch (t: Throwable) {
                record.buffer.appendLine("[Minis] job runner failed: ${t.message ?: t.javaClass.simpleName}")
                -1
            }
            finish(record, code)
        }
        return StartOutcome.Started(record.snapshot())
    }

    internal fun clampTimeout(ms: Long): Long =
        if (ms <= 0) DEFAULT_TIMEOUT_MS else ms.coerceIn(MIN_TIMEOUT_MS, MAX_TIMEOUT_MS)

    private fun newId(): String {
        while (true) {
            val id = "job_" + UUID.randomUUID().toString().replace("-", "").take(8)
            if (usedIds.add(id)) return id
        }
    }

    /** Drop the oldest FINISHED jobs past the history cap; running ones always stay. */
    private fun trimHistory(list: MutableList<Record>) {
        while (list.size > MAX_HISTORY_PER_SESSION) {
            val victim = list.indexOfFirst { it.state != State.RUNNING }
            if (victim < 0) return
            list.removeAt(victim)
        }
    }

    /** First transition wins. */
    private fun finish(record: Record, code: Int, reason: String? = null) {
        synchronized(lock) {
            if (record.state != State.RUNNING) return
            record.exitCode = code
            record.endedAtMs = clock()
            record.state = stateFor(
                code = code,
                killRequested = record.killRequested,
                elapsedMs = record.endedAtMs!! - record.startedAtMs,
                timeoutMs = record.timeoutMs,
            )
        }
        when {
            reason != null -> record.buffer.appendLine("[Minis] $reason")
            record.state == State.KILLED -> record.buffer.appendLine("[Minis] job killed")
            record.state == State.TIMED_OUT ->
                record.buffer.appendLine("[Minis] job timed out after ${formatDuration(record.timeoutMs)} and was killed")
        }
        record.buffer.close()
        record.done.complete(Unit)
    }

    /**
     * Exit code to final state. 124 is what the shell reports for its own
     * timeout, but a command may also exit 124 by itself: it is TIMED_OUT
     * only when the job really ran for its whole budget.
     */
    internal fun stateFor(code: Int, killRequested: Boolean, elapsedMs: Long, timeoutMs: Long): State = when {
        killRequested -> State.KILLED
        code == 124 && elapsedMs >= timeoutMs - TIMEOUT_SLACK_MS -> State.TIMED_OUT
        code == 0 -> State.COMPLETED
        else -> State.FAILED
    }

    private const val TIMEOUT_SLACK_MS = 1_000L

    // --------------------------------------------------------------- lookup

    /** This session's jobs, newest first. */
    fun list(sessionId: String): List<Snapshot> {
        val records = synchronized(lock) { sessions[key(sessionId)].orEmpty().toList() }
        records.forEach { if (it.state != State.RUNNING) it.reported = true }
        return records.sortedByDescending { it.startedAtMs }.map { it.snapshot() }
    }

    fun runningCount(sessionId: String): Int =
        synchronized(lock) { sessions[key(sessionId)].orEmpty().count { it.state == State.RUNNING } }

    private sealed interface Ref {
        data class Found(val record: Record) : Ref
        data class Ambiguous(val ids: List<String>) : Ref
        object Missing : Ref
    }

    /** An exact id, or a unique prefix of at least [MIN_PREFIX] characters, within one session. */
    private fun resolve(sessionId: String, ref: String): Ref {
        val r = ref.trim()
        if (r.isEmpty()) return Ref.Missing
        val records = synchronized(lock) { sessions[key(sessionId)].orEmpty().toList() }
        records.firstOrNull { it.id == r }?.let { return Ref.Found(it) }
        if (r.length < MIN_PREFIX) return Ref.Missing
        val hits = records.filter { it.id.startsWith(r) }
        return when (hits.size) {
            0 -> Ref.Missing
            1 -> Ref.Found(hits[0])
            else -> Ref.Ambiguous(hits.map { it.id })
        }
    }

    fun find(sessionId: String, ref: String): Lookup = when (val r = resolve(sessionId, ref)) {
        is Ref.Found -> Lookup.Found(r.record.snapshot())
        is Ref.Ambiguous -> Lookup.Ambiguous(r.ids)
        Ref.Missing -> Lookup.NotFound
    }

    // -------------------------------------------------------------- output

    fun output(sessionId: String, ref: String, tailLines: Int = DEFAULT_TAIL_LINES): OutputOutcome =
        when (val r = resolve(sessionId, ref)) {
            is Ref.Found -> {
                val rec = r.record
                if (rec.state != State.RUNNING) rec.reported = true
                rec.buffer.flush()
                OutputOutcome.Output(rec.snapshot(), rec.buffer.tail(clampTail(tailLines)))
            }
            is Ref.Ambiguous -> OutputOutcome.Ambiguous(r.ids)
            Ref.Missing -> OutputOutcome.NotFound
        }

    internal fun clampTail(lines: Int): Int = lines.coerceIn(1, MAX_TAIL_LINES)

    internal fun clampWait(ms: Long): Long = ms.coerceIn(0L, MAX_WAIT_MS)

    /**
     * Wait up to [timeoutMs] for the job to end. Suspends without holding a
     * thread, and is cancelled with the calling tool call (Stop, turn cancel)
     * without touching the job.
     */
    suspend fun wait(sessionId: String, ref: String, timeoutMs: Long, tailLines: Int = DEFAULT_TAIL_LINES): WaitOutcome {
        val rec = when (val r = resolve(sessionId, ref)) {
            is Ref.Found -> r.record
            is Ref.Ambiguous -> return WaitOutcome.Ambiguous(r.ids)
            Ref.Missing -> return WaitOutcome.NotFound
        }
        val finished = withTimeoutOrNull(clampWait(timeoutMs)) { rec.done.await(); true } ?: false
        if (finished) rec.reported = true
        rec.buffer.flush()
        return WaitOutcome.Done(rec.snapshot(), rec.buffer.tail(clampTail(tailLines)), finished)
    }

    // ---------------------------------------------------------------- kill

    suspend fun kill(sessionId: String, ref: String): KillOutcome {
        val rec = when (val r = resolve(sessionId, ref)) {
            is Ref.Found -> r.record
            is Ref.Ambiguous -> return KillOutcome.Ambiguous(r.ids)
            Ref.Missing -> return KillOutcome.NotFound
        }
        synchronized(lock) {
            if (rec.state != State.RUNNING) {
                rec.reported = true
                return KillOutcome.AlreadyFinished(rec.snapshot())
            }
            rec.killRequested = true
        }
        runCatching { rec.process?.stop() }
        val gone = withTimeoutOrNull(KILL_SETTLE_MS) { rec.done.await(); true } ?: false
        return if (gone) {
            rec.reported = true
            KillOutcome.Killed(rec.snapshot())
        } else {
            KillOutcome.Signalled(rec.snapshot())
        }
    }

    // ----------------------------------------------------------- reporting

    /**
     * One `<system-reminder>` naming this session's jobs that ended since the
     * agent last looked, or null. Each job is reported once; looking at a
     * finished job through list / output / wait / kill counts as seen.
     */
    fun drainFinishedNote(sessionId: String): String? {
        val now = clock()
        val due = synchronized(lock) {
            sessions[key(sessionId)].orEmpty()
                .filter { it.state != State.RUNNING && !it.reported }
                .onEach { it.reported = true }
                .map { it.snapshot() }
        }
        if (due.isEmpty()) return null
        return finishedNote(due, now)
    }

    internal fun finishedNote(jobs: List<Snapshot>, nowMs: Long): String = buildString {
        append("<system-reminder>")
        append(if (jobs.size == 1) "A background job ended" else "${jobs.size} background jobs ended")
        append(" since you last checked:")
        for (job in jobs) {
            append("\n- ").append(job.id).append(" ").append(job.state.name)
            job.exitCode?.let { append(" (exit ").append(it).append(")") }
            val end = job.endedAtMs ?: nowMs
            append(" after ").append(formatDuration(end - job.startedAtMs))
            append(": ").append(oneLine(job.command, 100))
        }
        append("\nRead what it printed with background_job action=output.</system-reminder>")
    }

    internal fun oneLine(text: String, max: Int): String {
        val flat = text.replace(Regex("\\s+"), " ").trim()
        return if (flat.length <= max) flat else flat.take(max - 1) + "…"
    }

    internal fun formatDuration(ms: Long): String {
        val s = (ms.coerceAtLeast(0) / 1000)
        return when {
            s < 60 -> "${s}s"
            s < 3600 -> "${s / 60}m${(s % 60).toString().padStart(2, '0')}s"
            else -> "${s / 3600}h${((s % 3600) / 60).toString().padStart(2, '0')}m"
        }
    }

    // ------------------------------------------------------------- cleanup

    /** The session is gone: kill its running jobs and forget all of them. */
    fun sessionDidTerminate(sessionId: String) {
        val records = synchronized(lock) { sessions.remove(key(sessionId)).orEmpty() }
        for (rec in records) {
            if (rec.state == State.RUNNING) {
                rec.killRequested = true
                runCatching { rec.process?.stop() }
            }
        }
    }

    /** Test seam: forget every job and the installed runner. */
    internal fun resetForTest() {
        synchronized(lock) {
            sessions.values.flatten().forEach { runCatching { it.process?.stop() } }
            sessions.clear()
        }
        runner = null
        logLocator = null
        clock = { System.currentTimeMillis() }
    }
}
