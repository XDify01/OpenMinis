// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.tools

import com.openminis.app.data.model.AgentToolDefinition
import com.openminis.app.data.model.AgentToolParam
import com.openminis.app.sandbox.jobs.BackgroundJobRegistry
import com.openminis.app.sandbox.jobs.BackgroundJobRegistry.State
import org.json.JSONArray
import org.json.JSONObject

/**
 * [T-agent-bg-jobs] `background_job`: run a long command detached from the
 * turn and come back to it. One tool, five actions:
 *
 *  - `start` (command, workdir?, timeout?) - returns a job_id at once;
 *  - `list` - this session's jobs, newest first;
 *  - `output` (job_id, tail_lines?) - the newest lines so far;
 *  - `wait` (job_id, wait_seconds?, tail_lines?) - block until it ends or the
 *    wait runs out, then the tail;
 *  - `kill` (job_id) - stop it; idempotent for a job that already ended.
 *
 * The tool only parses arguments and shapes JSON; state, caps and lifetimes
 * live in [BackgroundJobRegistry]. Ported from OpenMinis-Linux's JobTools
 * (its `input` / `signal` actions are left out: this fork's jobs have no
 * stdin pipe, and interactive programs belong in `agent_terminal`).
 */
object BackgroundJobTool {
    const val NAME = "background_job"

    val ACTIONS = listOf("start", "list", "output", "wait", "kill")

    fun definition(): AgentToolDefinition = AgentToolDefinition(
        name = NAME,
        description = "Run a long shell command as a BACKGROUND job in this chat's sandbox, without blocking " +
            "the conversation, and come back to it later in this turn or a later one. Use it for builds, " +
            "package installs, long test suites, downloads and dev servers - anything that takes more than a " +
            "minute or should keep running while you do other work. Actions: 'start' (command, optional " +
            "workdir and timeout) launches it and returns a job_id at once; 'list' shows this chat's jobs " +
            "with state (RUNNING / COMPLETED / FAILED / KILLED / TIMED_OUT) and exit code; 'output' " +
            "(job_id, tail_lines) returns the newest lines printed so far; 'wait' (job_id, wait_seconds) " +
            "blocks until the job ends or the wait runs out, then returns its state and newest lines; " +
            "'kill' (job_id) stops it and everything it started. The job runs in a fresh process like " +
            "shell_execute (same files, packages and environment; /bin/sh -c; stdin is empty, so it cannot " +
            "answer prompts - use agent_terminal for interactive programs). Its full log is written to " +
            "/var/minis/offloads/jobs/<job_id>.log (read it with file_read). " +
            "At most ${BackgroundJobRegistry.MAX_RUNNING_PER_SESSION} jobs run at once per chat. Jobs keep " +
            "running across turns and are not stopped by the Stop button; they end when they finish, are " +
            "killed, hit their timeout (default 4 h), or the chat is closed. When a job ends you are told " +
            "in a later tool result - you do not need to poll in a tight loop; prefer 'wait' with a " +
            "sensible wait_seconds, and kill jobs you no longer need.",
        parameters = mapOf(
            "tool_title" to AgentToolParam(
                "string",
                "A concise 5-10 word summary shown to the user (e.g. 'Build the kernel in the background', " +
                    "'Check on the test run'). Use the same language as the user.",
            ),
            "action" to AgentToolParam("string", "start, list, output, wait or kill.", enumValues = ACTIONS),
            "command" to AgentToolParam(
                "string",
                "start: the shell command to run. Multi-line is fine. No trailing '&' and no nohup needed - " +
                    "the job is already detached.",
            ),
            "workdir" to AgentToolParam(
                "string",
                "start, optional: directory to run in (e.g. /var/minis/workspace/myproj). The job fails at " +
                    "once if it does not exist.",
            ),
            "timeout" to AgentToolParam(
                "integer",
                "start, optional: seconds before the job is killed (default 14400 = 4 h, max 86400).",
            ),
            "job_id" to AgentToolParam(
                "string",
                "output / wait / kill: the job_id from start or list (a unique prefix of at least " +
                    "${BackgroundJobRegistry.MIN_PREFIX} characters works).",
            ),
            "tail_lines" to AgentToolParam(
                "integer",
                "output / wait, optional: how many of the newest lines to return (default " +
                    "${BackgroundJobRegistry.DEFAULT_TAIL_LINES}, max ${BackgroundJobRegistry.MAX_TAIL_LINES}).",
            ),
            "wait_seconds" to AgentToolParam(
                "integer",
                "wait, optional: longest time to wait for the job to end (default 60, max 1800). The call " +
                    "returns as soon as the job ends.",
            ),
        ),
        required = listOf("tool_title", "action"),
        propertyOrdering = listOf(
            "tool_title", "action", "command", "workdir", "timeout", "job_id", "tail_lines", "wait_seconds",
        ),
    )

    /** Validated arguments, or the error to return. Pure, for unit tests. */
    sealed interface Parsed {
        data class Start(val command: String, val workdir: String?, val timeoutMs: Long) : Parsed
        object ListJobs : Parsed
        data class Output(val jobId: String, val tailLines: Int) : Parsed
        data class Wait(val jobId: String, val waitMs: Long, val tailLines: Int) : Parsed
        data class Kill(val jobId: String) : Parsed
        data class Invalid(val message: String) : Parsed
    }

    fun parse(argsJson: String): Parsed {
        val args = try {
            JSONObject(argsJson)
        } catch (_: Exception) {
            return Parsed.Invalid("invalid JSON arguments")
        }
        val action = args.optString("action").trim().lowercase()
        fun jobId(): String? = args.optString("job_id").trim().ifEmpty { null }
        fun tail(): Int = BackgroundJobRegistry.clampTail(
            intArg(args, "tail_lines") ?: BackgroundJobRegistry.DEFAULT_TAIL_LINES,
        )
        return when (action) {
            "start" -> {
                val command = args.optString("command").trim()
                if (command.isEmpty()) return Parsed.Invalid("command is required for action=start")
                val workdir = args.optString("workdir").trim().ifEmpty { null }
                if (workdir != null && !workdir.startsWith("/")) {
                    return Parsed.Invalid("workdir must be an absolute path (got '$workdir')")
                }
                val timeoutSec = intArg(args, "timeout")
                val timeoutMs = BackgroundJobRegistry.clampTimeout(
                    if (timeoutSec == null || timeoutSec <= 0) BackgroundJobRegistry.DEFAULT_TIMEOUT_MS
                    else timeoutSec * 1000L,
                )
                Parsed.Start(command, workdir, timeoutMs)
            }
            "list" -> Parsed.ListJobs
            "output" -> jobId()?.let { Parsed.Output(it, tail()) }
                ?: Parsed.Invalid("job_id is required for action=output")
            "wait" -> jobId()?.let {
                val sec = intArg(args, "wait_seconds") ?: (BackgroundJobRegistry.DEFAULT_WAIT_MS / 1000).toInt()
                Parsed.Wait(it, BackgroundJobRegistry.clampWait(sec * 1000L), tail())
            } ?: Parsed.Invalid("job_id is required for action=wait")
            "kill" -> jobId()?.let { Parsed.Kill(it) } ?: Parsed.Invalid("job_id is required for action=kill")
            "" -> Parsed.Invalid("action is required: one of ${ACTIONS.joinToString(", ")}")
            else -> Parsed.Invalid("unknown action '$action': use one of ${ACTIONS.joinToString(", ")}")
        }
    }

    /** The model's `tool_title` (or `title`), for the transcript row. */
    internal fun titleOf(argsJson: String): String? = runCatching {
        val o = JSONObject(argsJson)
        o.optString("tool_title").trim().ifEmpty { o.optString("title").trim() }.ifEmpty { null }
    }.getOrNull()

    /** An integer that may arrive as a number or a numeric string; null when absent or not a number. */
    internal fun intArg(args: JSONObject, key: String): Int? {
        if (!args.has(key) || args.isNull(key)) return null
        return when (val v = args.opt(key)) {
            is Number -> v.toInt()
            is String -> v.trim().toDoubleOrNull()?.toInt()
            else -> null
        }
    }

    /**
     * @param sessionId the dispatching session (jobs are keyed by it).
     * @param fsSessionId the session whose files the job sees (a helper's parent).
     */
    suspend fun execute(argsJson: String, sessionId: String, fsSessionId: String): ToolExecutionResult {
        val title = titleOf(argsJson) ?: NAME
        fun ok(text: String) = ToolExecutionResult(text, true, toolTitle = title)
        fun err(text: String) = ToolExecutionResult("Error: $text", false, toolTitle = title)

        return when (val p = parse(argsJson)) {
            is Parsed.Invalid -> err(p.message)
            is Parsed.Start -> when (val o = BackgroundJobRegistry.start(sessionId, fsSessionId, p.command, p.workdir, p.timeoutMs)) {
                is BackgroundJobRegistry.StartOutcome.Started -> ok(
                    JSONObject().apply {
                        put("ok", true)
                        put("job_id", o.job.id)
                        put("state", o.job.state.name)
                        put("command", BackgroundJobRegistry.oneLine(o.job.command, 200))
                        o.job.workdir?.let { put("workdir", it) }
                        put("timeout_seconds", o.job.timeoutMs / 1000)
                        o.job.logPath?.let { put("log", it) }
                        put(
                            "note",
                            "Running in the background. Check it with action=output or action=wait and this " +
                                "job_id; you will also be told when it ends.",
                        )
                    }.toString(),
                )
                is BackgroundJobRegistry.StartOutcome.SessionLimit -> err(
                    "${o.running} background jobs are already running in this chat (max " +
                        "${BackgroundJobRegistry.MAX_RUNNING_PER_SESSION}). Use action=list, then kill the ones " +
                        "you no longer need or wait for one to finish.",
                )
                is BackgroundJobRegistry.StartOutcome.GlobalLimit -> err(
                    "${o.running} background jobs are running across all chats (max " +
                        "${BackgroundJobRegistry.MAX_RUNNING_TOTAL} in the app, to stay within Android's process " +
                        "limit). Wait for one to finish, or run this with shell_execute.",
                )
                BackgroundJobRegistry.StartOutcome.NoRunner -> err(
                    "background jobs are not available in this environment. Run the command with shell_execute.",
                )
                is BackgroundJobRegistry.StartOutcome.Failed -> err("could not start the job: ${o.reason}")
            }
            Parsed.ListJobs -> {
                val jobs = BackgroundJobRegistry.list(sessionId)
                if (jobs.isEmpty()) {
                    ok("No background jobs in this chat. Start one with action=start.")
                } else {
                    val arr = JSONArray()
                    jobs.forEach { arr.put(jobJson(it)) }
                    ok(JSONObject().put("count", jobs.size).put("jobs", arr).toString())
                }
            }
            is Parsed.Output -> when (val o = BackgroundJobRegistry.output(sessionId, p.jobId, p.tailLines)) {
                is BackgroundJobRegistry.OutputOutcome.Output -> ok(renderTail(o.job, o.tail, waited = null))
                is BackgroundJobRegistry.OutputOutcome.Ambiguous -> err(ambiguous(o.ids))
                BackgroundJobRegistry.OutputOutcome.NotFound -> err(notFound(p.jobId))
            }
            is Parsed.Wait -> when (val o = BackgroundJobRegistry.wait(sessionId, p.jobId, p.waitMs, p.tailLines)) {
                is BackgroundJobRegistry.WaitOutcome.Done -> ok(renderTail(o.job, o.tail, waited = o.finished to p.waitMs))
                is BackgroundJobRegistry.WaitOutcome.Ambiguous -> err(ambiguous(o.ids))
                BackgroundJobRegistry.WaitOutcome.NotFound -> err(notFound(p.jobId))
            }
            is Parsed.Kill -> when (val o = BackgroundJobRegistry.kill(sessionId, p.jobId)) {
                is BackgroundJobRegistry.KillOutcome.Killed ->
                    ok(jobJson(o.job).put("ok", true).put("note", "job killed").toString())
                is BackgroundJobRegistry.KillOutcome.AlreadyFinished ->
                    ok(jobJson(o.job).put("ok", true).put("note", "job had already ended; nothing to kill").toString())
                is BackgroundJobRegistry.KillOutcome.Signalled -> ok(
                    jobJson(o.job).put("ok", true)
                        .put("note", "stop sent; the process tree had not exited yet - check again with action=list")
                        .toString(),
                )
                is BackgroundJobRegistry.KillOutcome.Ambiguous -> err(ambiguous(o.ids))
                BackgroundJobRegistry.KillOutcome.NotFound -> err(notFound(p.jobId))
            }
        }
    }

    internal fun jobJson(job: BackgroundJobRegistry.Snapshot): JSONObject = JSONObject().apply {
        put("job_id", job.id)
        put("state", job.state.name)
        put("exit_code", job.exitCode ?: JSONObject.NULL)
        put("command", BackgroundJobRegistry.oneLine(job.command, 200))
        job.workdir?.let { put("workdir", it) }
        val end = job.endedAtMs ?: System.currentTimeMillis()
        put("runtime", BackgroundJobRegistry.formatDuration(end - job.startedAtMs))
        put("output_lines", job.outputLines)
        job.logPath?.let { put("log", it) }
    }

    /** Header line plus the tail; pure, for unit tests. */
    internal fun renderTail(
        job: BackgroundJobRegistry.Snapshot,
        tail: com.openminis.app.sandbox.jobs.JobOutputBuffer.Tail,
        waited: Pair<Boolean, Long>?,
        nowMs: Long = System.currentTimeMillis(),
    ): String = buildString {
        append("Job ").append(job.id).append(" [").append(job.state.name)
        job.exitCode?.let { append(", exit ").append(it) }
        append(", ").append(BackgroundJobRegistry.formatDuration((job.endedAtMs ?: nowMs) - job.startedAtMs))
        append("]")
        if (waited != null && !waited.first) {
            append(" - still running after waiting ").append(waited.second / 1000).append("s")
        }
        append("\n")
        if (tail.omittedLines > 0) {
            append("(").append(tail.omittedLines).append(" earlier line(s) not shown")
            job.logPath?.let { append("; full log: ").append(it) }
            append(")\n")
        }
        append(if (tail.text.isBlank()) "(no output yet)" else tail.text)
        if (job.state == State.RUNNING) {
            append("\n(still running: check again with action=output or action=wait, or stop it with action=kill)")
        }
    }

    private fun ambiguous(ids: List<String>) =
        "job_id prefix matches ${ids.size} jobs: ${ids.joinToString(", ")}. Give more characters."

    private fun notFound(ref: String) =
        "no background job '$ref' in this chat. Use action=list to see the jobs it has."
}
