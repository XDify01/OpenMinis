package com.openminis.app.sandbox.terminals

import com.openminis.app.sandbox.TerminalSanitizer
import com.openminis.app.sandbox.Utf8StreamDecoder

/**
 * [T-agent-terminal] The scroll stream of one agent terminal with a read
 * cursor: `agent_terminal read` returns what arrived since the previous read,
 * cleaned for the model.
 *
 * The raw text (escape sequences included) is kept in a window of the newest
 * [maxChars] characters. A reader that falls behind further than that loses
 * the oldest part and is told how much ([Read.droppedChars]). Cleaning happens
 * at read time, on exactly the slice being returned; an escape sequence the
 * PTY has only half delivered stays behind for the next read so it is never
 * cut into visible garbage ([TerminalSanitizer.incompleteEscapeStart]).
 *
 * Thread-safe: the PTY reader appends while a tool call reads.
 */
class TerminalTranscript(private val maxChars: Int = DEFAULT_MAX_CHARS) {
    private val lock = Any()
    private val decoder = Utf8StreamDecoder()
    private val window = StringBuilder()

    /** Absolute stream offset of `window[0]`. */
    private var base = 0L

    /** Absolute offset of the first character not yet returned by [readNew]. */
    private var cursor = 0L

    /** Characters ever received. */
    val totalChars: Long get() = synchronized(lock) { base + window.length }

    /** True when [readNew] would return something. */
    val hasUnread: Boolean get() = synchronized(lock) { base + window.length > cursor }

    fun append(bytes: ByteArray, offset: Int = 0, length: Int = bytes.size) {
        if (length <= 0) return
        synchronized(lock) {
            window.append(decoder.decode(bytes, offset, length))
            trim()
        }
    }

    fun appendText(text: String) {
        if (text.isEmpty()) return
        synchronized(lock) {
            window.append(text)
            trim()
        }
    }

    private fun trim() {
        val over = window.length - maxChars
        if (over > 0) {
            window.delete(0, over)
            base += over
        }
    }

    /**
     * Everything unread, cleaned, at most [maxReturn] characters (the newest
     * part is kept: it is what the program is doing now). The cursor moves to
     * the end, except over a trailing unfinished escape sequence.
     */
    fun readNew(maxReturn: Int = DEFAULT_MAX_RETURN): Read = synchronized(lock) {
        val start = maxOf(cursor, base)
        val dropped = start - cursor
        var raw = window.substring((start - base).toInt())
        val pending = TerminalSanitizer.incompleteEscapeStart(raw)
        if (pending >= 0) raw = raw.substring(0, pending)
        cursor = start + raw.length
        val clean = TerminalSanitizer.sanitizeStream(raw)
        if (clean.length <= maxReturn) {
            Read(clean, droppedChars = dropped, omittedChars = 0)
        } else {
            val cut = clean.length - maxReturn
            Read(clean.substring(cut), droppedChars = dropped, omittedChars = cut.toLong())
        }
    }

    /**
     * [text] is the new output. [droppedChars] raw characters scrolled out of
     * the window before they were read; [omittedChars] cleaned characters
     * were cut from the front to keep the reply short.
     */
    data class Read(val text: String, val droppedChars: Long, val omittedChars: Long)

    companion object {
        const val DEFAULT_MAX_CHARS = 256_000
        const val DEFAULT_MAX_RETURN = 12_000
    }
}

/**
 * [T-agent-terminal] Key names an agent may send, and how text is typed. Pure.
 */
object TerminalKeys {
    private val fixed: Map<String, String> = mapOf(
        "enter" to "\r",
        "return" to "\r",
        "tab" to "\t",
        "escape" to "\u001b",
        "esc" to "\u001b",
        "backspace" to "\u007f",
        "space" to " ",
        "delete" to "\u001b[3~",
        "home" to "\u001b[H",
        "end" to "\u001b[F",
        "page_up" to "\u001b[5~",
        "page_down" to "\u001b[6~",
        "insert" to "\u001b[2~",
        "f1" to "\u001bOP",
        "f2" to "\u001bOQ",
        "f3" to "\u001bOR",
        "f4" to "\u001bOS",
        "f5" to "\u001b[15~",
        "f10" to "\u001b[21~",
        "ctrl_backslash" to "\u001c",
    )

    private val arrows = mapOf("up" to 'A', "down" to 'B', "right" to 'C', "left" to 'D')

    /** The names [bytesFor] understands, for error messages. */
    val NAMES: List<String> = fixed.keys.toList() + arrows.keys + listOf("ctrl_a … ctrl_z")

    /**
     * Bytes for one key name, or null when it is not a key. Arrows follow the
     * terminal's cursor-key mode: full-screen programs switch to application
     * mode and expect `ESC O A` instead of `ESC [ A`.
     */
    fun bytesFor(name: String, applicationCursorKeys: Boolean = false): ByteArray? {
        val key = name.trim().lowercase().replace('-', '_').replace('+', '_')
        fixed[key]?.let { return it.toByteArray(Charsets.UTF_8) }
        arrows[key]?.let { final ->
            val intro = if (applicationCursorKeys) "\u001bO" else "\u001b["
            return (intro + final).toByteArray(Charsets.UTF_8)
        }
        if (key.length == 6 && key.startsWith("ctrl_") && key[5] in 'a'..'z') {
            return byteArrayOf((key[5] - 'a' + 1).toByte())
        }
        return null
    }

    /** Parse "up,up,enter" / "ctrl_c enter". Unknown names are returned in [Parsed.unknown]. */
    fun parse(spec: String, applicationCursorKeys: Boolean = false): Parsed {
        val bytes = java.io.ByteArrayOutputStream()
        val unknown = mutableListOf<String>()
        for (name in spec.split(',', ' ', '\n').map { it.trim() }.filter { it.isNotEmpty() }) {
            val b = bytesFor(name, applicationCursorKeys)
            if (b == null) unknown += name else bytes.write(b)
        }
        return Parsed(bytes.toByteArray(), unknown)
    }

    class Parsed(val bytes: ByteArray, val unknown: List<String>)

    /** The three signal shortcuts `agent_terminal signal` takes. */
    fun signalBytes(signal: String): ByteArray? = when (signal.trim().lowercase()) {
        "ctrl_c", "int", "sigint", "interrupt" -> byteArrayOf(0x03)
        "ctrl_d", "eof" -> byteArrayOf(0x04)
        "ctrl_z", "tstp", "sigtstp", "suspend" -> byteArrayOf(0x1a)
        "ctrl_backslash", "quit", "sigquit" -> byteArrayOf(0x1c)
        else -> null
    }

    /**
     * Typed text as a TTY wants it: every line ending becomes CR (Enter), the
     * kernel's ICRNL turns it back into a newline for the program. Mirrors
     * TerminalSession.sendText.
     */
    fun normalizeTyped(text: String): String = text.replace("\r\n", "\r").replace('\n', '\r')
}
