package com.openminis.app.ui.terminal.termux

import com.termux.terminal.TerminalEmulator
import com.termux.terminal.TerminalOutput

/**
 * A Termux [TerminalEmulator] with no view: the screen and scrollback of a
 * terminal nobody is looking at (the agent's own terminals). Not thread-safe;
 * the owner serializes [feed], [resize] and reads.
 *
 * [onResponse] gets what the emulator answers to the program (cursor position
 * reports, device attributes), which belongs on the PTY. [onOpen] gets the
 * app's `minis-open` OSC 1337 requests.
 */
class HeadlessTerminal(
    cols: Int,
    rows: Int,
    transcriptRows: Int = TerminalEmulator.DEFAULT_TERMINAL_TRANSCRIPT_ROWS,
    private val onResponse: (ByteArray) -> Unit = {},
    onOpen: ((url: String, float: Boolean) -> Unit)? = null,
) : TerminalOutput() {

    private val osc = onOpen?.let { MinisOscWatcher(it) }

    val emulator = TerminalEmulator(this, cols, rows, CELL_WIDTH_PX, CELL_HEIGHT_PX, transcriptRows, QuietTerminalClient)

    fun feed(bytes: ByteArray) {
        if (bytes.isEmpty()) return
        osc?.scan(bytes)
        emulator.append(bytes, bytes.size)
    }

    fun resize(cols: Int, rows: Int) = emulator.resize(cols, rows, CELL_WIDTH_PX, CELL_HEIGHT_PX)

    override fun write(data: ByteArray, offset: Int, count: Int) {
        if (count > 0) onResponse(data.copyOfRange(offset, offset + count))
    }

    override fun titleChanged(oldTitle: String?, newTitle: String?) {}
    override fun onCopyTextToClipboard(text: String?) {}
    override fun onPasteTextFromClipboard() {}
    override fun onBell() {}
    override fun onColorsChanged() {}

    companion object {
        /** Only reported to programs that ask for the window size in pixels (CSI 14 t). */
        const val CELL_WIDTH_PX = 10
        const val CELL_HEIGHT_PX = 20
    }
}
