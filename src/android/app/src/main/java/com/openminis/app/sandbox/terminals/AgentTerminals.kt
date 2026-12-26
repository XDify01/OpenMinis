// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.terminals

import android.content.Context
import com.openminis.app.sandbox.TerminalSession
import com.openminis.app.ui.terminal.termux.HeadlessTerminal
import com.openminis.app.ui.terminal.termux.TerminalText
import com.termux.terminal.TerminalEmulator
import java.util.UUID
import java.util.concurrent.ConcurrentHashMap
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

/**
 * [T-agent-terminal] Interactive PTY terminals the agent drives itself: for
 * programs one-shot `shell_execute` cannot run - REPLs, prompts that ask y/N
 * or a passphrase, full-screen TUIs, a server whose console it wants to watch.
 *
 * Each terminal IS a [TerminalSession], the same PTY + PRoot shell the user's
 * terminal screen uses, with the chat's own mounts. Around it this keeps two
 * views of what the program printed:
 *  - a [TerminalTranscript]: the scroll stream with a read cursor, so `read`
 *    returns what is new since the last read;
 *  - a Termux [TerminalEmulator] (the same one the terminal screen draws,
 *    here without a view, see [HeadlessTerminal]): the actual screen and
 *    scrollback, so `snapshot` - and `read` while a full-screen program owns
 *    the alternate screen - shows what a person would see instead of a
 *    stream of cursor movements.
 *
 * Limits: [MAX_PER_SESSION] live terminals per session, [MAX_TOTAL] in the
 * app; an open past the limit is refused with the list to close from, rather
 * than silently killing a terminal the agent may still need. Exited terminals
 * cost nothing and are pruned once their last output was read. Terminals end
 * with `close` or with their session ([sessionDidTerminate]); the Stop button
 * does not reach them.
 *
 * The tool surface (open / send / read / signal / close / list) follows
 * OpenMinis-Linux's MinisTerminals; the engine underneath is this fork's.
 */
object AgentTerminals {

    const val MAX_PER_SESSION = 3
    const val MAX_TOTAL = 6

    const val DEFAULT_COLS = 100
    const val DEFAULT_ROWS = 30
    val COLS_RANGE = 20..300
    val ROWS_RANGE = 5..120

    const val DEFAULT_READ_WAIT_MS = 1_000L
    const val MAX_READ_WAIT_MS = 15_000L

    /** Output that has gone quiet this long ends a read early. */
    internal const val QUIET_MS = 300L
    internal const val POLL_MS = 50L
    internal const val EXIT_DRAIN_MS = 200L

    /** How long an initial command waits for the shell. */
    internal const val BOOT_TIMEOUT_MS = 30_000L

    /**
     * TerminalSession types `cd /var/minis && clear` 300 ms after start and
     * prints its banner at 600 ms; a first command typed before that would be
     * wiped by the clear.
     */
    internal const val PRELUDE_MS = 900L

    const val DEFAULT_SCROLLBACK_LINES = 0
    const val MAX_SCROLLBACK_LINES = 2_000

    enum class Status { BOOTING, RUNNING, EXITED }

    /** The PTY a terminal drives. [SessionHandle] in the app; a fake in tests. */
    interface Handle {
        val status: Status

        /** Boot the shell with [fsSessionId]'s mounts; every output chunk goes to [onBytes]. */
        fun start(fsSessionId: String, cols: Int, rows: Int, onBytes: (ByteArray) -> Unit)

        fun write(bytes: ByteArray)
        fun resize(cols: Int, rows: Int)

        /** Kill the shell and release everything. Idempotent. */
        fun stop()
    }

    fun interface Factory {
        fun create(): Handle
    }

    @Volatile
    private var factory: Factory? = null

    /** Wire the PTY factory; called once from MinisApp. Tests install a fake. */
    fun install(factory: Factory) {
        this.factory = factory
    }

    fun install(context: Context) {
        val app = context.applicationContext
        install { SessionHandle(app) }
    }

    @Volatile
    internal var clock: () -> Long = { System.currentTimeMillis() }

    private val commandScope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
    private val sessions = ConcurrentHashMap<String, MutableList<Terminal>>()
    private val lock = Any()

    internal class Terminal(
        val id: String,
        val key: String,
        val handle: Handle,
        @Volatile var cols: Int,
        @Volatile var rows: Int,
        val createdAtMs: Long,
        val command: String?,
    ) {
        val transcript = TerminalTranscript()
        val screenLock = Any()

        /** Answers the program asks for (DSR cursor reports, device attributes) go back to the PTY. */
        val terminal = HeadlessTerminal(
            cols = cols,
            rows = rows,
            transcriptRows = MAX_SCROLLBACK_LINES,
            onResponse = { bytes -> runCatching { handle.write(bytes) } },
            // `minis-open` in an agent terminal opens for the chat that owns it.
            onOpen = { url, float ->
                com.openminis.app.terminal.MinisOpenUrlBroker.offer(url, key.takeUnless { it == DEFAULT_KEY }, float)
            },
        )
        val emulator: TerminalEmulator get() = terminal.emulator
        @Volatile var lastActivityMs: Long = createdAtMs
        @Volatile var lastOutputMs: Long = 0L
        @Volatile var exitSeenAtMs: Long? = null
        @Volatile var commandPending: Boolean = command != null

        fun onBytes(bytes: ByteArray, now: Long) {
            transcript.append(bytes)
            synchronized(screenLock) { terminal.feed(bytes) }
            lastOutputMs = now
        }
    }

    data class Info(
        val id: String,
        val status: Status,
        val cols: Int,
        val rows: Int,
        val createdAtMs: Long,
        val lastActivityMs: Long,
        val command: String?,
        val unread: Boolean,
    )

    sealed interface OpenOutcome {
        data class Opened(val info: Info, val commandQueued: Boolean) : OpenOutcome
        data class LimitReached(val open: List<Info>, val sessionLimit: Boolean) : OpenOutcome
        object NoFactory : OpenOutcome
        data class Failed(val reason: String) : OpenOutcome
    }

    data class ReadResult(
        val info: Info,
        val output: TerminalTranscript.Read,
        /** The visible screen, when a full-screen program owns it. */
        val screen: String?,
        val booting: Boolean,
        val commandPending: Boolean,
    )

    data class Snapshot(
        val info: Info,
        val screen: String,
        val scrollback: String?,
        val cursorRow: Int,
        val cursorCol: Int,
        val alternateScreen: Boolean,
        val title: String,
    )

    sealed interface Outcome<out T> {
        data class Ok<T>(val value: T) : Outcome<T>
        data class Error(val message: String) : Outcome<Nothing>
    }

    private const val DEFAULT_KEY = "__default__"

    private fun key(sessionId: String) = sessionId.ifBlank { DEFAULT_KEY }

    private fun Terminal.info() = Info(
        id = id,
        status = if (exitSeenAtMs != null) Status.EXITED else handle.status,
        cols = cols,
        rows = rows,
        createdAtMs = createdAtMs,
        lastActivityMs = lastActivityMs,
        command = command,
        unread = transcript.hasUnread,
    )

    private fun Terminal.refreshExit(now: Long) {
        if (exitSeenAtMs == null && handle.status == Status.EXITED) exitSeenAtMs = now
    }

    internal fun clampCols(c: Int?) = (c ?: DEFAULT_COLS).coerceIn(COLS_RANGE)
    internal fun clampRows(r: Int?) = (r ?: DEFAULT_ROWS).coerceIn(ROWS_RANGE)
    internal fun clampWait(ms: Long?) = (ms ?: DEFAULT_READ_WAIT_MS).coerceIn(0L, MAX_READ_WAIT_MS)

    // ----------------------------------------------------------------- open

    fun open(sessionId: String, fsSessionId: String, command: String?, cols: Int?, rows: Int?): OpenOutcome {
        val make = factory ?: return OpenOutcome.NoFactory
        val k = key(sessionId)
        val c = clampCols(cols)
        val r = clampRows(rows)
        val now = clock()
        val cmd = command?.trim()?.ifEmpty { null }
        val terminal = synchronized(lock) {
            prune(now)
            val mine = sessions[k].orEmpty().filter { it.isLive() }
            if (mine.size >= MAX_PER_SESSION) {
                return OpenOutcome.LimitReached(mine.map { it.info() }, sessionLimit = true)
            }
            val all = sessions.values.sumOf { list -> list.count { it.isLive() } }
            if (all >= MAX_TOTAL) return OpenOutcome.LimitReached(mine.map { it.info() }, sessionLimit = false)
            val handle = try {
                make.create()
            } catch (t: Throwable) {
                return OpenOutcome.Failed(t.message ?: t.javaClass.simpleName)
            }
            val t = Terminal(newId(), k, handle, c, r, now, cmd)
            sessions.getOrPut(k) { mutableListOf() }.add(t)
            t
        }
        try {
            terminal.handle.start(fsSessionId.ifBlank { k }, c, r) { bytes -> terminal.onBytes(bytes, clock()) }
        } catch (t: Throwable) {
            synchronized(lock) { sessions[k]?.remove(terminal) }
            runCatching { terminal.handle.stop() }
            return OpenOutcome.Failed(t.message ?: t.javaClass.simpleName)
        }
        if (cmd != null) commandScope.launch { typeInitialCommand(terminal, cmd) }
        return OpenOutcome.Opened(terminal.info(), commandQueued = cmd != null)
    }

    private suspend fun typeInitialCommand(t: Terminal, command: String) {
        val bootDeadline = clock() + BOOT_TIMEOUT_MS
        while (t.handle.status == Status.BOOTING && clock() < bootDeadline) delay(POLL_MS)
        if (t.handle.status != Status.RUNNING) {
            t.commandPending = false
            return
        }
        delay(PRELUDE_MS)
        if (t.handle.status == Status.RUNNING) {
            t.handle.write((TerminalKeys.normalizeTyped(command) + "\r").toByteArray(Charsets.UTF_8))
        }
        t.commandPending = false
    }

    private fun Terminal.isLive() = exitSeenAtMs == null && handle.status != Status.EXITED

    /** Exited terminals whose output was read (or that ended long ago) are forgotten. */
    private fun prune(now: Long) {
        for ((k, list) in sessions) {
            list.forEach { it.refreshExit(now) }
            list.removeAll { t ->
                val exited = t.exitSeenAtMs ?: return@removeAll false
                !t.transcript.hasUnread || now - exited > EXITED_RETENTION_MS
            }
            if (list.isEmpty()) sessions.remove(k, list)
        }
    }

    private const val EXITED_RETENTION_MS = 10 * 60_000L

    private fun newId(): String = "term_" + UUID.randomUUID().toString().replace("-", "").take(6)

    private fun find(sessionId: String, id: String): Terminal? {
        val ref = id.trim()
        if (ref.isEmpty()) return null
        return synchronized(lock) { sessions[key(sessionId)].orEmpty().firstOrNull { it.id == ref } }
    }

    private fun notFound(id: String) = Outcome.Error(
        "no terminal '$id' in this session (it may have been closed, or its session ended). " +
            "Use action=list to see open terminals.",
    )

    // ----------------------------------------------------------------- send

    /** Type [text] (newlines become Enter), then [keys], then Enter when [pressEnter]. */
    fun send(sessionId: String, id: String, text: String, keys: String?, pressEnter: Boolean): Outcome<Info> {
        val t = find(sessionId, id) ?: return notFound(id)
        val now = clock()
        t.refreshExit(now)
        if (t.exitSeenAtMs != null) return Outcome.Error("terminal $id has exited; read its final output, then close it")
        val appCursor = synchronized(t.screenLock) { t.emulator.isCursorKeysApplicationMode }
        val parsedKeys = keys?.let { TerminalKeys.parse(it, appCursor) }
        if (parsedKeys != null && parsedKeys.unknown.isNotEmpty()) {
            return Outcome.Error(
                "unknown key(s): ${parsedKeys.unknown.joinToString(", ")}. Known: ${TerminalKeys.NAMES.joinToString(", ")}",
            )
        }
        val out = java.io.ByteArrayOutputStream()
        if (text.isNotEmpty()) out.write(TerminalKeys.normalizeTyped(text).toByteArray(Charsets.UTF_8))
        parsedKeys?.let { out.write(it.bytes) }
        if (pressEnter) out.write('\r'.code)
        if (out.size() == 0) return Outcome.Error("nothing to send: give text, keys, or press_enter=true")
        t.handle.write(out.toByteArray())
        t.lastActivityMs = now
        return Outcome.Ok(t.info())
    }

    fun signal(sessionId: String, id: String, signal: String): Outcome<Info> {
        val bytes = TerminalKeys.signalBytes(signal)
            ?: return Outcome.Error("signal must be ctrl_c, ctrl_d, ctrl_z or ctrl_backslash")
        val t = find(sessionId, id) ?: return notFound(id)
        val now = clock()
        t.refreshExit(now)
        if (t.exitSeenAtMs != null) return Outcome.Error("terminal $id has exited; there is nothing to signal")
        t.handle.write(bytes)
        t.lastActivityMs = now
        return Outcome.Ok(t.info())
    }

    // ----------------------------------------------------------------- read

    /**
     * New output since the last read. Waits up to [waitMs] for something to
     * arrive, and returns early once output has gone quiet for [QUIET_MS] or
     * the program exited - a read never hangs the turn.
     */
    suspend fun read(sessionId: String, id: String, waitMs: Long?, maxChars: Int = TerminalTranscript.DEFAULT_MAX_RETURN): Outcome<ReadResult> {
        val t = find(sessionId, id) ?: return notFound(id)
        val start = clock()
        val deadline = start + clampWait(waitMs)
        while (true) {
            val now = clock()
            t.refreshExit(now)
            // The exit notice is emitted just before the state flips; give the
            // collector a moment to deliver it.
            val exitedAt = t.exitSeenAtMs
            if (exitedAt != null && now - exitedAt >= EXIT_DRAIN_MS) break
            if (t.transcript.hasUnread && !t.commandPending && now - t.lastOutputMs >= QUIET_MS) break
            if (now >= deadline) break
            delay(POLL_MS)
        }
        val alt = synchronized(t.screenLock) { t.emulator.isAlternateBufferActive }
        val output = t.transcript.readNew(maxChars)
        val screen = if (alt) synchronized(t.screenLock) { screenText(t.emulator) } else null
        if (output.text.isNotEmpty()) t.lastActivityMs = clock()
        return Outcome.Ok(
            ReadResult(
                info = t.info(),
                output = if (alt) output.copy(text = "") else output,
                screen = screen,
                booting = t.handle.status == Status.BOOTING,
                commandPending = t.commandPending,
            ),
        )
    }

    /** The screen as a person would see it now, plus optionally the scrollback above it. */
    fun snapshot(sessionId: String, id: String, scrollbackLines: Int?): Outcome<Snapshot> {
        val t = find(sessionId, id) ?: return notFound(id)
        t.refreshExit(clock())
        val want = (scrollbackLines ?: DEFAULT_SCROLLBACK_LINES).coerceIn(0, MAX_SCROLLBACK_LINES)
        return synchronized(t.screenLock) {
            val em = t.emulator
            Outcome.Ok(
                Snapshot(
                    info = t.info(),
                    screen = screenText(em),
                    scrollback = if (want > 0) scrollbackText(em, want).ifEmpty { null } else null,
                    cursorRow = em.cursorRow,
                    cursorCol = em.cursorCol,
                    alternateScreen = em.isAlternateBufferActive,
                    title = em.title.orEmpty(),
                ),
            )
        }
    }

    // ---------------------------------------------------------- resize/close

    fun resize(sessionId: String, id: String, cols: Int?, rows: Int?): Outcome<Info> {
        val t = find(sessionId, id) ?: return notFound(id)
        val c = clampCols(cols ?: t.cols)
        val r = clampRows(rows ?: t.rows)
        synchronized(t.screenLock) { t.terminal.resize(c, r) }
        t.cols = c
        t.rows = r
        t.handle.resize(c, r)
        t.lastActivityMs = clock()
        return Outcome.Ok(t.info())
    }

    fun close(sessionId: String, id: String): Outcome<Info> {
        val t = find(sessionId, id) ?: return notFound(id)
        synchronized(lock) { sessions[t.key]?.remove(t) }
        runCatching { t.handle.stop() }
        t.exitSeenAtMs = t.exitSeenAtMs ?: clock()
        return Outcome.Ok(t.info())
    }

    fun list(sessionId: String): List<Info> {
        val now = clock()
        return synchronized(lock) {
            sessions[key(sessionId)].orEmpty().onEach { it.refreshExit(now) }.map { it.info() }
        }.sortedBy { it.createdAtMs }
    }

    /** The session is gone: stop all of its terminals. */
    fun sessionDidTerminate(sessionId: String) {
        val terminals = synchronized(lock) { sessions.remove(key(sessionId)).orEmpty() }
        terminals.forEach { runCatching { it.handle.stop() } }
    }

    internal fun resetForTest() {
        synchronized(lock) {
            sessions.values.flatten().forEach { runCatching { it.handle.stop() } }
            sessions.clear()
        }
        factory = null
        clock = { System.currentTimeMillis() }
    }

    // ------------------------------------------------------------ rendering

    /** The active buffer's visible rows, trailing blanks and empty bottom rows dropped. */
    internal fun screenText(em: TerminalEmulator): String = TerminalText.screenText(em)

    /**
     * The last [lines] lines of scrollback above the screen. Termux keeps
     * none for the alternate screen, so this is empty while a full-screen
     * program has it open.
     */
    internal fun scrollbackText(em: TerminalEmulator, lines: Int): String = TerminalText.scrollbackText(em, lines)

    /** Production [Handle]: the user terminal's [TerminalSession]. */
    private class SessionHandle(context: Context) : Handle {
        private val session = TerminalSession(context)
        private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)

        override val status: Status
            get() = when (session.state.value) {
                TerminalSession.State.RUNNING -> Status.RUNNING
                TerminalSession.State.STOPPED -> Status.EXITED
                else -> Status.BOOTING
            }

        override fun start(fsSessionId: String, cols: Int, rows: Int, onBytes: (ByteArray) -> Unit) {
            // Subscribe BEFORE starting: outputBytes replays nothing, so a
            // collector that attached later would miss the first prompt.
            scope.launch(start = CoroutineStart.UNDISPATCHED) {
                session.outputBytes.collect { onBytes(it) }
            }
            session.start(fsSessionId, cols, rows)
        }

        override fun write(bytes: ByteArray) = session.sendRawBytes(bytes)

        override fun resize(cols: Int, rows: Int) = session.setWindowSize(cols, rows)

        override fun stop() {
            session.stop()
            scope.cancel()
        }
    }
}
