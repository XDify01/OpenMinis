package com.openminis.app.ui.terminal.termux

import com.termux.terminal.TerminalEmulator

/**
 * Plain-text views of a Termux [TerminalEmulator]'s buffer, for "Copy All"
 * and the agent terminals' `read` / `snapshot`.
 *
 * Rows come from Termux's own [com.termux.terminal.TerminalBuffer.getSelectedText],
 * so a wide (CJK, emoji) character is one character, with no padding space.
 * Trailing blanks on a row are dropped, except on a row that wrapped into the
 * next one, where Termux keeps them as real text.
 */
object TerminalText {

    /**
     * [#451] Everything a person can scroll through: the scrollback, then the
     * screen, with soft-wrapped lines joined again and the empty rows under the
     * last output dropped. While a full-screen program has the alternate screen
     * open, that screen is what is copied (it has no scrollback of its own).
     */
    fun copyAll(em: TerminalEmulator): String {
        val screen = em.screen
        val text = screen.getSelectedText(0, -screen.activeTranscriptRows, em.mColumns, em.mRows - 1, true)
        return text.split('\n').map { it.trimEnd() }.dropLastWhile { it.isEmpty() }.joinToString("\n")
    }

    /** The visible screen, one line per row, trailing blanks and empty bottom rows dropped. */
    fun screenText(em: TerminalEmulator): String =
        (0 until em.mRows).map { rowText(em, it) }.dropLastWhile { it.isEmpty() }.joinToString("\n")

    /**
     * The last [lines] rows of scrollback above the screen, or "" when there is
     * none. Termux keeps no scrollback for the alternate screen, and the main
     * screen's is not reachable while it is open, so this is "" then too.
     */
    fun scrollbackText(em: TerminalEmulator, lines: Int): String {
        if (lines <= 0 || em.isAlternateBufferActive) return ""
        val history = em.screen.activeTranscriptRows
        val take = minOf(lines, history)
        return (-take until 0).joinToString("\n") { rowText(em, it) }
    }

    /** One row (negative = scrollback) as text, without trailing blanks. */
    fun rowText(em: TerminalEmulator, row: Int): String =
        em.screen.getSelectedText(0, row, em.mColumns, row, false).trimEnd()
}
