package com.openminis.app.ui.terminal.termux

import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * [#451] Terminal "Copy All" and the agent terminals' screen text, read from
 * Termux's buffer: no padding space after wide characters, scrollback first,
 * the alternate screen while it is open.
 */
class TerminalTextTest {

    private fun terminal(cols: Int = 20, rows: Int = 5, output: String) =
        HeadlessTerminal(cols, rows).also { it.feed(output.toByteArray(Charsets.UTF_8)) }

    @Test
    fun rowsLoseTrailingBlanksAndEmptyRowsBelowTheOutputGo() {
        val t = terminal(output = "hello   \r\n\r\nworld\r\n")
        // The blank line between stays; the empty rows under "world" do not.
        assertEquals("hello\n\nworld", TerminalText.copyAll(t.emulator))
    }

    @Test
    fun wideCharactersCarryNoPaddingSpace() {
        val t = terminal(output = "中文 ok\r\n日本語😀x")
        assertEquals("中文 ok\n日本語😀x", TerminalText.copyAll(t.emulator))
    }

    @Test
    fun scrollbackComesBeforeTheScreen() {
        val lines = (1..10).map { "line $it" }
        val t = terminal(rows = 3, output = lines.joinToString("\r\n"))
        assertEquals(lines.joinToString("\n"), TerminalText.copyAll(t.emulator))
    }

    @Test
    fun aWrappedLineIsCopiedAsOneLine() {
        val t = terminal(cols = 10, output = "0123456789abcdef\r\nnext")
        assertEquals("0123456789abcdef\nnext", TerminalText.copyAll(t.emulator))
        // On screen it is still two rows.
        assertEquals("0123456789\nabcdef\nnext", TerminalText.screenText(t.emulator))
    }

    @Test
    fun anEmptyTerminalCopiesNothing() {
        assertEquals("", TerminalText.copyAll(HeadlessTerminal(20, 5).emulator))
        assertEquals("", TerminalText.copyAll(terminal(output = "   \r\n  ").emulator))
    }

    @Test
    fun theAlternateScreenIsWhatIsCopiedWhileItIsOpen() {
        val t = terminal(output = "shell history\r\n\u001B[?1049h\u001B[Hvim screen")
        assertEquals("vim screen", TerminalText.copyAll(t.emulator))
        t.feed("\u001B[?1049l".toByteArray())
        assertEquals("shell history", TerminalText.copyAll(t.emulator))
    }

    @Test
    fun scrollbackTextIsTheRowsAboveTheScreen() {
        val t = terminal(rows = 3, output = (1..6).joinToString("\r\n") { "line $it" })
        assertEquals("line 2\nline 3", TerminalText.scrollbackText(t.emulator, 2))
        assertEquals("line 1\nline 2\nline 3", TerminalText.scrollbackText(t.emulator, 50))
        assertEquals("", TerminalText.scrollbackText(t.emulator, 0))
    }

    @Test
    fun theEmulatorAnswersThePtyThroughTheTerminal() {
        val answers = mutableListOf<String>()
        val t = HeadlessTerminal(20, 5, onResponse = { answers += String(it, Charsets.UTF_8) })
        t.feed("ab\u001B[6n".toByteArray())
        assertEquals(listOf("\u001B[1;3R"), answers)
    }

    @Test
    fun theAppsOscIsSeenAndNotDrawn() {
        val opened = mutableListOf<String>()
        val t = HeadlessTerminal(40, 5, onOpen = { url, _ -> opened += url })
        t.feed("a\u001B]1337;MinisOpenURL=https://example.com\u0007b".toByteArray())
        assertEquals(listOf("https://example.com"), opened)
        assertEquals("ab", TerminalText.screenText(t.emulator))
    }
}
