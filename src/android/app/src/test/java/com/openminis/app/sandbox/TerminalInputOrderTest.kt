package com.openminis.app.sandbox

import android.app.Application
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import java.io.ByteArrayOutputStream
import java.util.concurrent.CompletableFuture
import java.util.concurrent.LinkedBlockingQueue
import kotlin.random.Random

/**
 * Pasting into the terminal scrambled the text: "git config --global
 * credential.helper store" reached the shell as "gto icnfig --global
 * credetial.helpers tnoer".
 *
 * Termux's soft-keyboard InputConnection commits pasted text one code point
 * at a time, and [TerminalSession.sendRawBytes] ran each write as its own
 * coroutine on Dispatchers.IO, so the writes raced. Bytes must reach the PTY
 * in exactly the order they were sent.
 */
@RunWith(RobolectricTestRunner::class)
@Config(application = Application::class)
class TerminalInputOrderTest {

    /**
     * A PTY whose writes are slow and uneven, like a real master under load:
     * each write sleeps a little and sometimes accepts only part of the bytes.
     */
    private class SlowPty : TerminalSession.Pty {
        val written = ByteArrayOutputStream()
        private val toRead = LinkedBlockingQueue<ByteArray>()
        private val exit = CompletableFuture<Int>()
        private val random = Random(42)

        override fun forkExec(
            cmd: String, argv: Array<String>, envp: Array<String>, cwd: String?,
            cols: Int, rows: Int, outPid: IntArray,
        ): Int {
            outPid[0] = 4242
            return 7
        }

        override fun readBytes(fd: Int, buf: ByteArray, off: Int, len: Int): Int {
            val chunk = toRead.take()
            if (chunk.isEmpty()) return -5
            chunk.copyInto(buf, off)
            return chunk.size
        }

        override fun writeBytes(fd: Int, buf: ByteArray, off: Int, len: Int): Int {
            var pause = 0
            var take = len
            synchronized(random) {
                pause = random.nextInt(3)
                if (len > 1 && random.nextInt(4) == 0) take = random.nextInt(1, len)
            }
            if (pause > 0) Thread.sleep(pause.toLong())
            synchronized(written) { written.write(buf, off, take) }
            return take
        }

        override fun setWindowSize(fd: Int, cols: Int, rows: Int) = 0
        override fun closeFd(fd: Int) = 0
        override fun sendSignal(pid: Int, sig: Int): Int {
            toRead.put(ByteArray(0))
            exit.complete(-(128 + sig))
            return 0
        }
        override fun waitFor(pid: Int): Int = exit.get()

        fun writtenBytes(): ByteArray = synchronized(written) { written.toByteArray() }
    }

    private val pty = SlowPty()
    private var session: TerminalSession? = null

    @After
    fun tearDown() {
        session?.stop()
    }

    private fun runningSession(): TerminalSession {
        val s = TerminalSession(org.robolectric.RuntimeEnvironment.getApplication(), pty) {
            TerminalSession.Spawn(listOf("/fake/proot", "/bin/sh"), linkedMapOf("TERM" to "xterm"), null)
        }
        session = s
        s.start()
        waitUntil("RUNNING") { s.state.value == TerminalSession.State.RUNNING }
        return s
    }

    private fun waitUntil(what: String, timeoutMs: Long = 10_000, condition: () -> Boolean) {
        val deadline = System.currentTimeMillis() + timeoutMs
        while (!condition()) {
            if (System.currentTimeMillis() > deadline) throw AssertionError("timed out waiting for: $what")
            Thread.sleep(10)
        }
    }

    @Test
    fun `a paste sent one code point at a time arrives in order`() {
        val s = runningSession()
        val text = "git config --global credential.helper store; echo 'héllo wörld 日本語 🚀'\r"
        val expected = buildString { repeat(8) { append(text) } }

        // What the soft keyboard does with a paste: one sendRawBytes per code point.
        var i = 0
        while (i < expected.length) {
            val cp = expected.codePointAt(i)
            val n = Character.charCount(cp)
            s.sendRawBytes(expected.substring(i, i + n).toByteArray(Charsets.UTF_8))
            i += n
        }

        val want = expected.toByteArray(Charsets.UTF_8)
        waitUntil("all bytes written") { pty.writtenBytes().size >= want.size }
        assertEquals(expected, String(pty.writtenBytes(), Charsets.UTF_8))
    }

    @Test
    fun `a large paste and the keys after it keep their order`() {
        val s = runningSession()
        // Several CHUNK_SIZE pieces with short writes in between, then typed keys.
        val big = (0 until 9_000).joinToString("") { ('a' + it % 26).toString() }
        s.sendText(big)
        s.sendRawBytes("XYZ".toByteArray())
        s.sendRawBytes(byteArrayOf(0x03))

        val want = big.toByteArray() + "XYZ".toByteArray() + byteArrayOf(0x03)
        waitUntil("all bytes written") { pty.writtenBytes().size >= want.size }
        assertEquals(String(want), String(pty.writtenBytes()))
    }

    @Test
    fun `writes from several threads each stay whole and in their own order`() {
        val s = runningSession()
        val threads = (0 until 4).map { t ->
            Thread {
                repeat(200) { n -> s.sendRawBytes("<$t:$n>".toByteArray()) }
            }
        }
        threads.forEach { it.start() }
        threads.forEach { it.join() }

        val total = (0 until 4).sumOf { t -> (0 until 200).sumOf { n -> "<$t:$n>".length } }
        waitUntil("all bytes written") { pty.writtenBytes().size >= total }
        val tokens = Regex("<(\\d+):(\\d+)>").findAll(String(pty.writtenBytes())).toList()
        assertEquals(800, tokens.size)
        for (t in 0 until 4) {
            val seq = tokens.filter { it.groupValues[1] == "$t" }.map { it.groupValues[2].toInt() }
            assertEquals("thread $t's writes in send order", (0 until 200).toList(), seq)
        }
    }
}
