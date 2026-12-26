package com.openminis.app.ui.terminal.termux

import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * The app's OSC 1337 requests (`minis-open`), which Termux's emulator ignores,
 * picked out of the PTY stream. [PAR-261101-07] Payloads are UTF-8.
 */
class MinisOscWatcherTest {

    private val opened = mutableListOf<Pair<String, Boolean>>()
    private val watcher = MinisOscWatcher { url, float -> opened += url to float }

    private fun feed(vararg parts: ByteArray) = parts.forEach { watcher.scan(it) }
    private fun osc(text: String, terminator: ByteArray = byteArrayOf(0x07)) =
        byteArrayOf(0x1B) + "]$text".toByteArray(Charsets.UTF_8) + terminator

    @Test
    fun `MinisOpenURL with BEL or ST`() {
        feed(osc("1337;MinisOpenURL=https://example.com/a"))
        feed(osc("1337;MinisOpenURL=https://example.com/b", byteArrayOf(0x1B, 0x5C)))
        assertEquals(listOf("https://example.com/a" to false, "https://example.com/b" to false), opened)
    }

    @Test
    fun `MinisOpenFloat asks for the floating preview`() {
        feed(osc("1337;MinisOpenFloat=minis://workspace/x.html"))
        assertEquals(listOf("minis://workspace/x.html" to true), opened)
    }

    @Test
    fun `a sequence split across reads is still seen`() {
        val bytes = "text \u001B]1337;MinisOpenURL=https://example.com/中文\u0007 more".toByteArray(Charsets.UTF_8)
        for (cut in 1 until bytes.size) {
            opened.clear()
            feed(bytes.copyOfRange(0, cut), bytes.copyOfRange(cut, bytes.size))
            assertEquals("cut at $cut", listOf("https://example.com/中文" to false), opened)
        }
    }

    @Test
    fun `other OSC numbers and other iTerm keys are ignored`() {
        feed(osc("0;window title"), osc("1337;SetMark"), osc("1337;CurrentDir=/root"), osc("13370;MinisOpenURL=x"))
        assertEquals(emptyList<Pair<String, Boolean>>(), opened)
    }

    @Test
    fun `an empty url is ignored`() {
        feed(osc("1337;MinisOpenURL="))
        assertEquals(emptyList<Pair<String, Boolean>>(), opened)
    }

    @Test
    fun `broken UTF-8 becomes a replacement character`() {
        feed(byteArrayOf(0x1B, 0x5D) + "1337;MinisOpenURL=a".toByteArray() + byteArrayOf(0xE6.toByte()) + "b".toByteArray() + byteArrayOf(0x07))
        assertEquals(listOf("a\uFFFDb" to false), opened)
    }

    @Test
    fun `an OSC cut short by a new escape does not swallow the next one`() {
        feed(
            "\u001B]1337;MinisOpenURL=https://lost".toByteArray(),
            osc("1337;MinisOpenURL=https://kept"),
        )
        assertEquals(listOf("https://kept" to false), opened)
    }

    @Test
    fun `the buffer is empty for the next sequence`() {
        feed(osc("1337;MinisOpenURL=https://one"), osc("1337;MinisOpenURL=https://two"))
        assertEquals(listOf("https://one" to false, "https://two" to false), opened)
    }

    @Test
    fun `an oversized payload is dropped`() {
        val big = "x".repeat(MinisOscWatcher.MAX_PAYLOAD)
        feed(osc("1337;MinisOpenURL=https://$big"), osc("1337;MinisOpenURL=https://after"))
        assertEquals(listOf("https://after" to false), opened)
    }
}
