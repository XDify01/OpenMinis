// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.tools

import com.openminis.app.data.model.AgentToolDefinition
import com.openminis.app.data.model.AgentToolParam
import com.openminis.app.sandbox.terminals.AgentTerminals
import org.json.JSONArray
import org.json.JSONObject

/**
 * [T-agent-terminal] `agent_terminal`: interactive PTY terminals the agent
 * drives itself, for programs shell_execute cannot run (REPLs, y/N and
 * passphrase prompts, full-screen TUIs, a server's console).
 *
 * Argument parsing and JSON shaping only; terminals, caps and teardown live in
 * [AgentTerminals]. Ported from OpenMinis-Linux's TerminalTools, with
 * `snapshot` and `resize` added and `send` taking key names.
 */
object AgentTerminalTool {
    const val NAME = "agent_terminal"

    val ACTIONS = listOf("open", "send", "read", "snapshot", "signal", "resize", "close", "list")

    fun definition(): AgentToolDefinition = AgentToolDefinition(
        name = NAME,
        description = "Interactive PTY terminal in this chat's sandbox (same files and packages as shell_execute). " +
            "Use it ONLY for programs that need a real terminal or keep asking for input: REPLs (python3, " +
            "node, sqlite3), prompts that ask y/N or a passphrase (ssh, gh auth login), full-screen TUIs " +
            "(vim, htop, less), or a server whose console you want to watch and type into. For one-shot " +
            "commands use shell_execute; for long non-interactive work use background_job. Actions: 'open' " +
            "(optional command typed once the shell is up, cols, rows) returns a terminal_id; 'send' types " +
            "text (newlines become Enter) and/or key names (keys: 'up,up,enter', 'ctrl_c', 'escape', 'tab', " +
            "'f1'...), press_enter appends Enter; 'read' returns the NEW output since the last read - it " +
            "waits up to wait_ms for output and returns early once output goes quiet, so call it again " +
            "rather than in a tight loop; while a full-screen program is running it returns the visible " +
            "screen instead; 'snapshot' returns the visible screen and cursor, plus scrollback_lines of " +
            "history above it; 'signal' sends ctrl_c / ctrl_d / ctrl_z / ctrl_backslash; 'resize' changes " +
            "cols/rows; 'close' kills the terminal and everything running in it; 'list' shows this chat's " +
            "terminals. At most ${AgentTerminals.MAX_PER_SESSION} terminals are open per chat - close the " +
            "ones you are done with. Terminals survive across turns and the Stop button; they end on close " +
            "or when the chat is closed.",
        parameters = mapOf(
            "tool_title" to AgentToolParam(
                "string",
                "A concise 5-10 word summary shown to the user (e.g. 'Open a Python REPL', 'Answer the " +
                    "install prompt'). Use the same language as the user.",
            ),
            "action" to AgentToolParam("string", "One of: ${ACTIONS.joinToString(", ")}.", enumValues = ACTIONS),
            "terminal_id" to AgentToolParam(
                "string",
                "The terminal_id from open or list (send, read, snapshot, signal, resize, close).",
            ),
            "command" to AgentToolParam(
                "string",
                "open, optional: a command typed into the shell once it has started. Omit for a bare shell.",
            ),
            "cols" to AgentToolParam(
                "integer",
                "open / resize: width in columns (default ${AgentTerminals.DEFAULT_COLS}, " +
                    "${AgentTerminals.COLS_RANGE.first}-${AgentTerminals.COLS_RANGE.last}).",
            ),
            "rows" to AgentToolParam(
                "integer",
                "open / resize: height in rows (default ${AgentTerminals.DEFAULT_ROWS}, " +
                    "${AgentTerminals.ROWS_RANGE.first}-${AgentTerminals.ROWS_RANGE.last}).",
            ),
            "text" to AgentToolParam("string", "send: text to type. Newlines are sent as Enter."),
            "keys" to AgentToolParam(
                "string",
                "send, optional: key names to press after text, separated by commas or spaces: enter, tab, " +
                    "escape, backspace, delete, up, down, left, right, home, end, page_up, page_down, space, " +
                    "f1-f5, f10, ctrl_a ... ctrl_z.",
            ),
            "press_enter" to AgentToolParam(
                "boolean",
                "send: press Enter after text and keys (default true when text is given, false otherwise).",
            ),
            "signal" to AgentToolParam(
                "string",
                "signal: ctrl_c (interrupt), ctrl_d (end of input), ctrl_z (suspend) or ctrl_backslash (quit).",
                enumValues = listOf("ctrl_c", "ctrl_d", "ctrl_z", "ctrl_backslash"),
            ),
            "wait_ms" to AgentToolParam(
                "integer",
                "read, optional: longest wait for new output in ms (default ${AgentTerminals.DEFAULT_READ_WAIT_MS}, " +
                    "max ${AgentTerminals.MAX_READ_WAIT_MS}).",
            ),
            "scrollback_lines" to AgentToolParam(
                "integer",
                "snapshot, optional: also return this many lines of history above the screen " +
                    "(default 0, max ${AgentTerminals.MAX_SCROLLBACK_LINES}).",
            ),
        ),
        required = listOf("tool_title", "action"),
        propertyOrdering = listOf(
            "tool_title", "action", "terminal_id", "command", "cols", "rows",
            "text", "keys", "press_enter", "signal", "wait_ms", "scrollback_lines",
        ),
    )

    /** Validated arguments, or the error to return. Pure, for unit tests. */
    sealed interface Parsed {
        data class Open(val command: String?, val cols: Int?, val rows: Int?) : Parsed
        data class Send(val id: String, val text: String, val keys: String?, val pressEnter: Boolean) : Parsed
        data class Read(val id: String, val waitMs: Long) : Parsed
        data class Snapshot(val id: String, val scrollbackLines: Int) : Parsed
        data class Signal(val id: String, val signal: String) : Parsed
        data class Resize(val id: String, val cols: Int?, val rows: Int?) : Parsed
        data class Close(val id: String) : Parsed
        object ListTerminals : Parsed
        data class Invalid(val message: String) : Parsed
    }

    fun parse(argsJson: String): Parsed {
        val args = try {
            JSONObject(argsJson)
        } catch (_: Exception) {
            return Parsed.Invalid("invalid JSON arguments")
        }
        val action = args.optString("action").trim().lowercase()
        val id = args.optString("terminal_id").trim()
        fun needId(): Parsed.Invalid? =
            if (id.isEmpty()) Parsed.Invalid("terminal_id is required for action=$action") else null
        fun int(key: String) = BackgroundJobTool.intArg(args, key)
        return when (action) {
            "open" -> Parsed.Open(args.optString("command").trim().ifEmpty { null }, int("cols"), int("rows"))
            "send" -> needId() ?: run {
                // Not trimmed: leading spaces and a trailing newline are what the user would type.
                val text = if (args.isNull("text")) "" else args.optString("text")
                val keys = args.optString("keys").trim().ifEmpty { null }
                val pressEnter = if (args.has("press_enter") && !args.isNull("press_enter")) {
                    boolArg(args.opt("press_enter")) ?: return Parsed.Invalid("press_enter must be true or false")
                } else {
                    text.isNotEmpty() && keys == null && !text.endsWith("\n")
                }
                if (text.isEmpty() && keys == null && !pressEnter) {
                    return Parsed.Invalid("send needs text, keys, or press_enter=true")
                }
                Parsed.Send(id, text, keys, pressEnter)
            }
            "read" -> needId() ?: Parsed.Read(id, AgentTerminals.clampWait(int("wait_ms")?.toLong()))
            "snapshot" -> needId() ?: Parsed.Snapshot(
                id,
                (int("scrollback_lines") ?: AgentTerminals.DEFAULT_SCROLLBACK_LINES)
                    .coerceIn(0, AgentTerminals.MAX_SCROLLBACK_LINES),
            )
            "signal" -> needId() ?: run {
                val sig = args.optString("signal").trim()
                if (sig.isEmpty()) Parsed.Invalid("signal is required: ctrl_c, ctrl_d, ctrl_z or ctrl_backslash")
                else Parsed.Signal(id, sig)
            }
            "resize" -> needId() ?: run {
                val c = int("cols")
                val r = int("rows")
                if (c == null && r == null) Parsed.Invalid("resize needs cols and/or rows") else Parsed.Resize(id, c, r)
            }
            "close" -> needId() ?: Parsed.Close(id)
            "list" -> Parsed.ListTerminals
            "" -> Parsed.Invalid("action is required: one of ${ACTIONS.joinToString(", ")}")
            else -> Parsed.Invalid("unknown action '$action': use one of ${ACTIONS.joinToString(", ")}")
        }
    }

    private fun boolArg(v: Any?): Boolean? = when (v) {
        is Boolean -> v
        is String -> when (v.trim().lowercase()) {
            "true", "yes", "1" -> true
            "false", "no", "0" -> false
            else -> null
        }
        is Number -> v.toInt() != 0
        else -> null
    }

    suspend fun execute(argsJson: String, sessionId: String, fsSessionId: String): ToolExecutionResult {
        val title = BackgroundJobTool.titleOf(argsJson) ?: NAME
        fun ok(json: JSONObject) = ToolExecutionResult(json.toString(), true, toolTitle = title)
        fun err(text: String) = ToolExecutionResult("Error: $text", false, toolTitle = title)
        fun <T> AgentTerminals.Outcome<T>.or(block: (T) -> ToolExecutionResult): ToolExecutionResult = when (this) {
            is AgentTerminals.Outcome.Ok -> block(value)
            is AgentTerminals.Outcome.Error -> err(message)
        }

        return when (val p = parse(argsJson)) {
            is Parsed.Invalid -> err(p.message)
            is Parsed.Open -> when (val o = AgentTerminals.open(sessionId, fsSessionId, p.command, p.cols, p.rows)) {
                is AgentTerminals.OpenOutcome.Opened -> ok(
                    infoJson(o.info).put("ok", true).put(
                        "note",
                        if (o.commandQueued) "the shell is starting; your command is typed once it is up - " +
                            "use action=read to see the output"
                        else "the shell is starting - use action=read to see the prompt",
                    ),
                )
                is AgentTerminals.OpenOutcome.LimitReached -> err(
                    (if (o.sessionLimit) "this chat already has ${AgentTerminals.MAX_PER_SESSION} open terminals"
                    else "the app already has ${AgentTerminals.MAX_TOTAL} open agent terminals") +
                        ". Close one first (action=close): " +
                        o.open.joinToString(", ") { "${it.id}${it.command?.let { c -> " (${c.take(40)})" } ?: ""}" },
                )
                AgentTerminals.OpenOutcome.NoFactory -> err("terminals are not available in this environment")
                is AgentTerminals.OpenOutcome.Failed -> err("could not open a terminal: ${o.reason}")
            }
            is Parsed.Send -> AgentTerminals.send(sessionId, p.id, p.text, p.keys, p.pressEnter).or {
                ok(JSONObject().put("ok", true).put("terminal_id", it.id).put("note", "sent - use action=read to see the result"))
            }
            is Parsed.Read -> AgentTerminals.read(sessionId, p.id, p.waitMs).or { r -> ok(readJson(r, p.waitMs)) }
            is Parsed.Snapshot -> AgentTerminals.snapshot(sessionId, p.id, p.scrollbackLines).or { s ->
                ok(
                    infoJson(s.info).apply {
                        put("ok", true)
                        put("alternate_screen", s.alternateScreen)
                        put("cursor", JSONObject().put("row", s.cursorRow).put("col", s.cursorCol))
                        if (s.title.isNotEmpty()) put("title", s.title)
                        s.scrollback?.let { put("scrollback", it) }
                        put("screen", s.screen)
                    },
                )
            }
            is Parsed.Signal -> AgentTerminals.signal(sessionId, p.id, p.signal).or {
                ok(JSONObject().put("ok", true).put("terminal_id", it.id).put("signal", p.signal))
            }
            is Parsed.Resize -> AgentTerminals.resize(sessionId, p.id, p.cols, p.rows).or { ok(infoJson(it).put("ok", true)) }
            is Parsed.Close -> AgentTerminals.close(sessionId, p.id).or {
                ok(JSONObject().put("ok", true).put("closed", it.id))
            }
            Parsed.ListTerminals -> {
                val list = AgentTerminals.list(sessionId)
                val arr = JSONArray()
                list.forEach { arr.put(infoJson(it)) }
                ok(JSONObject().put("ok", true).put("count", list.size).put("terminals", arr))
            }
        }
    }

    internal fun infoJson(info: AgentTerminals.Info): JSONObject = JSONObject().apply {
        put("terminal_id", info.id)
        put("status", info.status.name.lowercase())
        put("cols", info.cols)
        put("rows", info.rows)
        info.command?.let { put("command", it.take(200)) }
        if (info.unread) put("unread_output", true)
    }

    /** The read reply; pure, for unit tests. */
    internal fun readJson(r: AgentTerminals.ReadResult, waitMs: Long): JSONObject = JSONObject().apply {
        put("ok", true)
        put("terminal_id", r.info.id)
        put("status", r.info.status.name.lowercase())
        if (r.screen != null) {
            put("screen", r.screen)
        } else {
            put("new_output", r.output.text)
        }
        if (r.output.droppedChars > 0 || r.output.omittedChars > 0) {
            put(
                "truncated",
                "older output was not shown (${r.output.droppedChars + r.output.omittedChars} chars); " +
                    "use action=snapshot with scrollback_lines for history",
            )
        }
        val note = when {
            r.info.status == AgentTerminals.Status.EXITED -> "the shell has exited; this is its final output. Close the terminal."
            r.booting -> "the terminal is still starting; read again shortly"
            r.commandPending -> "your first command has not been typed yet; read again shortly"
            r.screen != null -> "a full-screen program owns the terminal; this is its visible screen"
            r.output.text.isEmpty() -> "no new output within ${waitMs}ms - the program may be waiting for input " +
                "(send it some, or signal ctrl_c), or still working (read again)"
            else -> null
        }
        note?.let { put("note", it) }
    }
}
