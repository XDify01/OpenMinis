package com.openminis.app.sandbox.jobs

import com.openminis.app.sandbox.TerminalSanitizer
import java.io.File
import java.io.Writer

/**
 * [T-agent-bg-jobs] What a background job has printed, kept bounded.
 *
 * Two places, each with its own cap:
 *  - an in-memory ring of the newest lines ([maxTailLines] lines and
 *    [maxTailChars] characters, whichever is hit first), which is what
 *    `background_job output` / `wait` show;
 *  - an optional spill file, the full log the model can open with file_read
 *    at a guest path. It stops growing at [maxSpillBytes] with one closing
 *    line that says so; the ring keeps following the tail after that, so the
 *    end of a runaway log is never lost.
 *
 * Lines arrive already split and capped by [com.openminis.app.sandbox.ShellLineFeeder]
 * (8 KB a line). Each is cleaned with [TerminalSanitizer.sanitizeStream] on
 * the way in, so progress bars fold to their last state and colour codes never
 * reach the model or the file.
 *
 * Thread-safe: the job's reader thread appends while tool calls read.
 */
class JobOutputBuffer(
    private val maxTailLines: Int = DEFAULT_MAX_TAIL_LINES,
    private val maxTailChars: Int = DEFAULT_MAX_TAIL_CHARS,
    private val spillFile: File? = null,
    private val maxSpillBytes: Long = DEFAULT_MAX_SPILL_BYTES,
) {
    private val lock = Any()
    private val ring = ArrayDeque<String>()
    private var ringChars = 0L

    /** Lines ever appended (the ring may hold fewer). */
    var totalLines: Long = 0L
        private set

    /** Characters ever appended, after cleaning. */
    var totalChars: Long = 0L
        private set

    /** Bytes written to [spillFile] so far, the closing note included. */
    var spillBytes: Long = 0L
        private set

    /** True once the spill file hit its cap and stopped growing. */
    var spillCapped: Boolean = false
        private set

    private var spillWriter: Writer? = null
    private var spillBroken = false

    fun appendLine(raw: String) {
        val line = TerminalSanitizer.sanitizeStream(raw).trimEnd('\n')
        synchronized(lock) {
            totalLines++
            totalChars += line.length
            ring.addLast(line)
            ringChars += line.length
            while (ring.size > maxTailLines || (ringChars > maxTailChars && ring.size > 1)) {
                ringChars -= ring.removeFirst().length
            }
            spill(line)
        }
    }

    /**
     * The newest [lines] lines, oldest first. [Tail.omittedLines] counts what
     * came before them, whether it was asked away or already left the ring.
     */
    fun tail(lines: Int): Tail = synchronized(lock) {
        val want = lines.coerceAtLeast(1)
        val take = minOf(want, ring.size)
        val text = ring.drop(ring.size - take).joinToString("\n")
        Tail(text = text, shownLines = take, omittedLines = totalLines - take)
    }

    /** Flush and close the spill file; further lines stay in memory only. */
    fun close() = synchronized(lock) {
        runCatching { spillWriter?.flush() }
        runCatching { spillWriter?.close() }
        spillWriter = null
        spillBroken = true
    }

    /** Push buffered spill bytes to disk so a file_read sees them. */
    fun flush() = synchronized(lock) {
        runCatching { spillWriter?.flush() }
        Unit
    }

    private fun spill(line: String) {
        val file = spillFile ?: return
        if (spillCapped || spillBroken) return
        val bytes = line.toByteArray(Charsets.UTF_8).size + 1L
        val writer = spillWriter ?: try {
            file.parentFile?.mkdirs()
            file.bufferedWriter(Charsets.UTF_8).also { spillWriter = it }
        } catch (_: Exception) {
            spillBroken = true
            return
        }
        try {
            if (spillBytes + bytes > maxSpillBytes) {
                val note = spillCapNote(maxSpillBytes)
                writer.write(note)
                writer.write("\n")
                writer.flush()
                spillBytes += note.length + 1L
                spillCapped = true
                return
            }
            writer.write(line)
            writer.write("\n")
            spillBytes += bytes
        } catch (_: Exception) {
            spillBroken = true
        }
    }

    data class Tail(val text: String, val shownLines: Int, val omittedLines: Long)

    companion object {
        const val DEFAULT_MAX_TAIL_LINES = 4_000
        const val DEFAULT_MAX_TAIL_CHARS = 512_000
        const val DEFAULT_MAX_SPILL_BYTES = 16L * 1024 * 1024

        fun spillCapNote(capBytes: Long): String =
            "[Minis] log file capped at ${capBytes / (1024 * 1024)} MB; later output is kept only in " +
                "memory (background_job output shows the newest lines)."
    }
}
