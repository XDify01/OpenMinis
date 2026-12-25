package com.openminis.app.sandbox.terminals

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** [T-agent-terminal] The read cursor over a terminal's stream, and key names. */
class TerminalTranscriptTest {

    private fun TerminalTranscript.feed(s: String) = append(s.toByteArray(Charsets.UTF_8))

    @Test
    fun `each read returns only what is new`() {
        val t = TerminalTranscript()
        t.feed("$ ls\r\na  b\r\n$ ")
        assertTrue(t.hasUnread)
        assertEquals("$ ls\na  b\n$ ", t.readNew().text)
        assertFalse(t.hasUnread)
        assertEquals("", t.readNew().text)
        t.feed("echo hi\r\nhi\r\n")
        assertEquals("echo hi\nhi\n", t.readNew().text)
    }

    @Test
    fun `a half-delivered escape sequence waits for the next read`() {
        val t = TerminalTranscript()
        t.feed("ok \u001b[3")
        assertEquals("ok ", t.readNew().text)
        t.feed("2mgreen\u001b[0m")
        assertEquals("green", t.readNew().text)
    }

    @Test
    fun `a multibyte character split across chunks survives`() {
        val t = TerminalTranscript()
        val bytes = "中文".toByteArray(Charsets.UTF_8)
        t.append(bytes, 0, 2)
        t.append(bytes, 2, bytes.size - 2)
        assertEquals("中文", t.readNew().text)
    }

    @Test
    fun `a reader that falls behind the window is told how much it lost`() {
        val t = TerminalTranscript(maxChars = 10)
        t.feed("0123456789ABCDE")
        val r = t.readNew()
        assertEquals("56789ABCDE", r.text)
        assertEquals(5L, r.droppedChars)
        assertEquals(15L, t.totalChars)
    }

    @Test
    fun `a long read keeps the newest part`() {
        val t = TerminalTranscript()
        t.feed("x".repeat(30) + "END")
        val r = t.readNew(maxReturn = 10)
        assertEquals("x".repeat(7) + "END", r.text)
        assertEquals(23L, r.omittedChars)
    }

    @Test
    fun `key names map to terminal bytes`() {
        assertArrayEquals("\r".toByteArray(), TerminalKeys.bytesFor("Enter"))
        assertArrayEquals("\u001b[A".toByteArray(), TerminalKeys.bytesFor("up"))
        assertArrayEquals("\u001bOA".toByteArray(), TerminalKeys.bytesFor("up", applicationCursorKeys = true))
        assertArrayEquals(byteArrayOf(3), TerminalKeys.bytesFor("ctrl_c"))
        assertArrayEquals(byteArrayOf(26), TerminalKeys.bytesFor("ctrl-z"))
        assertArrayEquals("\u001b[6~".toByteArray(), TerminalKeys.bytesFor("page_down"))
        assertNull(TerminalKeys.bytesFor("hyperspace"))
        assertNull(TerminalKeys.bytesFor("ctrl_1"))
    }

    @Test
    fun `a key list is parsed in order and unknown names are reported`() {
        val p = TerminalKeys.parse("down, down enter")
        assertArrayEquals("\u001b[B\u001b[B\r".toByteArray(), p.bytes)
        assertTrue(p.unknown.isEmpty())
        assertEquals(listOf("warp"), TerminalKeys.parse("tab,warp").unknown)
    }

    @Test
    fun `signals and typed text`() {
        assertArrayEquals(byteArrayOf(3), TerminalKeys.signalBytes("ctrl_c"))
        assertArrayEquals(byteArrayOf(4), TerminalKeys.signalBytes("EOF"))
        assertNull(TerminalKeys.signalBytes("kill"))
        assertEquals("a\rb\rc", TerminalKeys.normalizeTyped("a\r\nb\nc"))
    }
}
