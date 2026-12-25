package com.openminis.app.sandbox

import org.junit.Assert.assertEquals
import org.junit.Test

/** [T-agent-bg-jobs] Stream-slice cleaning for background job lines and agent terminal reads. */
class TerminalSanitizerStreamTest {

    @Test
    fun `crlf becomes lf and nothing is trimmed`() {
        assertEquals("  indented\n\n\nprompt$ ", TerminalSanitizer.sanitizeStream("  indented\r\n\r\n\r\nprompt$ "))
    }

    @Test
    fun `escape sequences and control bytes go, text stays`() {
        assertEquals("red plain", TerminalSanitizer.sanitizeStream("\u001b[31mred\u001b[0m plain\u0007"))
        assertEquals("title gone", TerminalSanitizer.sanitizeStream("\u001b]0;my title\u0007title gone"))
    }

    @Test
    fun `carriage return overwrites fold like a terminal`() {
        assertEquals("BBAA", TerminalSanitizer.sanitizeStream("AAAA\rBB"))
        assertEquals("100%", TerminalSanitizer.sanitizeStream(" 50%\r\u001b[K100%"))
    }

    @Test
    fun `an unterminated escape at the end is found`() {
        assertEquals(4, TerminalSanitizer.incompleteEscapeStart("abc \u001b"))
        assertEquals(3, TerminalSanitizer.incompleteEscapeStart("abc\u001b[38;5"))
        assertEquals(2, TerminalSanitizer.incompleteEscapeStart("ab\u001b]0;title"))
        assertEquals(0, TerminalSanitizer.incompleteEscapeStart("\u001b("))
    }

    @Test
    fun `complete sequences and plain text are not pending`() {
        assertEquals(-1, TerminalSanitizer.incompleteEscapeStart("plain"))
        assertEquals(-1, TerminalSanitizer.incompleteEscapeStart("x\u001b[0m"))
        assertEquals(-1, TerminalSanitizer.incompleteEscapeStart("x\u001b]0;t\u0007"))
        assertEquals(-1, TerminalSanitizer.incompleteEscapeStart("x\u001b]0;t\u001b\\"))
        assertEquals(-1, TerminalSanitizer.incompleteEscapeStart("x\u001b(B"))
        // A stray ESC far back is not a pending sequence.
        assertEquals(-1, TerminalSanitizer.incompleteEscapeStart("\u001b[" + "1".repeat(100)))
    }
}
