package com.openminis.app.sandbox.terminals

import com.openminis.app.sandbox.terminals.AgentTerminals.OpenOutcome
import com.openminis.app.sandbox.terminals.AgentTerminals.Outcome
import com.openminis.app.sandbox.terminals.AgentTerminals.Status
import java.util.concurrent.CopyOnWriteArrayList
import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/** [T-agent-terminal] AgentTerminals bookkeeping over a fake PTY. */
class AgentTerminalsTest {

    private class FakePty : AgentTerminals.Handle {
        @Volatile override var status: Status = Status.BOOTING
        lateinit var emit: (ByteArray) -> Unit
        var fsSession: String? = null
        var size: Pair<Int, Int>? = null
        val written = CopyOnWriteArrayList<String>()
        @Volatile var stopped = false

        override fun start(fsSessionId: String, cols: Int, rows: Int, onBytes: (ByteArray) -> Unit) {
            fsSession = fsSessionId
            size = cols to rows
            emit = onBytes
        }
        override fun write(bytes: ByteArray) { written += String(bytes, Charsets.UTF_8) }
        override fun resize(cols: Int, rows: Int) { size = cols to rows }
        override fun stop() { stopped = true; status = Status.EXITED }
        fun print(s: String) = emit(s.toByteArray(Charsets.UTF_8))
    }

    private val ptys = CopyOnWriteArrayList<FakePty>()

    @Before
    fun setUp() {
        AgentTerminals.resetForTest()
        AgentTerminals.install(AgentTerminals.Factory { FakePty().also { ptys += it } })
    }

    @After
    fun tearDown() = AgentTerminals.resetForTest()

    private fun open(session: String = "s1", command: String? = null, fs: String = session): String {
        val o = AgentTerminals.open(session, fs, command, null, null)
        assertTrue("expected Opened, got $o", o is OpenOutcome.Opened)
        return (o as OpenOutcome.Opened).info.id
    }

    private fun <T> Outcome<T>.ok(): T = (this as? Outcome.Ok<T>)?.value ?: error("expected Ok, got $this")

    @Test
    fun `open boots a pty with the chat's mounts and default size`() {
        val id = open(session = "helper", fs = "parent")
        val pty = ptys.single()
        assertEquals("parent", pty.fsSession)
        assertEquals(AgentTerminals.DEFAULT_COLS to AgentTerminals.DEFAULT_ROWS, pty.size)
        assertTrue(id.startsWith("term_"))
        assertEquals(Status.BOOTING, AgentTerminals.list("helper").single().status)
    }

    @Test
    fun `read returns new output once it goes quiet, then nothing`() = runBlocking {
        val id = open()
        val pty = ptys.single()
        pty.status = Status.RUNNING
        pty.print("\u001b[1m$\u001b[0m python3\r\n>>> ")
        val first = AgentTerminals.read("s1", id, 2_000).ok()
        assertEquals("$ python3\n>>> ", first.output.text)
        assertNull(first.screen)
        val t0 = System.currentTimeMillis()
        val second = AgentTerminals.read("s1", id, 200).ok()
        assertEquals("", second.output.text)
        assertTrue("waited about wait_ms", System.currentTimeMillis() - t0 >= 150)
    }

    @Test
    fun `send types text, keys and enter as terminal bytes`() {
        val id = open()
        val pty = ptys.single()
        pty.status = Status.RUNNING
        AgentTerminals.send("s1", id, "print(1)\nprint(2)", keys = null, pressEnter = true).ok()
        AgentTerminals.send("s1", id, "", keys = "up,enter", pressEnter = false).ok()
        assertEquals(listOf("print(1)\rprint(2)\r", "\u001b[A\r"), pty.written.toList())
    }

    @Test
    fun `arrow keys follow the application cursor mode the program set`() {
        val id = open()
        val pty = ptys.single()
        pty.status = Status.RUNNING
        pty.print("\u001b[?1h") // DECCKM on, as vim / less set it
        AgentTerminals.send("s1", id, "", keys = "down", pressEnter = false).ok()
        assertEquals("\u001bOB", pty.written.last())
    }

    @Test
    fun `unknown keys and empty sends are refused`() {
        val id = open()
        ptys.single().status = Status.RUNNING
        val bad = AgentTerminals.send("s1", id, "", keys = "warp", pressEnter = false)
        assertTrue(bad is Outcome.Error && bad.message.contains("warp"))
        assertTrue(AgentTerminals.send("s1", id, "", keys = null, pressEnter = false) is Outcome.Error)
        assertTrue(ptys.single().written.isEmpty())
    }

    @Test
    fun `a full-screen program is read as its screen`() = runBlocking {
        val id = open(command = null)
        val pty = ptys.single()
        pty.status = Status.RUNNING
        pty.print("\u001b[?1049h\u001b[H\u001b[2JTop line\r\n  second\u001b[5;1Hstatus bar")
        val r = AgentTerminals.read("s1", id, 1_000).ok()
        assertEquals("", r.output.text)
        assertEquals("Top line\n  second\n\n\nstatus bar", r.screen)
        val snap = AgentTerminals.snapshot("s1", id, 0).ok()
        assertTrue(snap.alternateScreen)
        assertEquals(4, snap.cursorRow)
    }

    @Test
    fun `snapshot shows scrollback above the screen on request`() {
        val id = open()
        val pty = ptys.single()
        pty.status = Status.RUNNING
        AgentTerminals.resize("s1", id, 40, 5).ok()
        assertEquals(40 to 5, pty.size)
        pty.print((1..12).joinToString("\r\n") { "line $it" })
        val snap = AgentTerminals.snapshot("s1", id, 3).ok()
        assertEquals("line 8\nline 9\nline 10\nline 11\nline 12", snap.screen)
        assertEquals("line 5\nline 6\nline 7", snap.scrollback)
    }

    @Test
    fun `the per-session limit refuses and lists what is open, close frees a slot`() {
        val ids = (1..AgentTerminals.MAX_PER_SESSION).map { open() }
        val o = AgentTerminals.open("s1", "s1", null, null, null)
        assertTrue(o is OpenOutcome.LimitReached)
        assertEquals(ids.toSet(), (o as OpenOutcome.LimitReached).open.map { it.id }.toSet())
        AgentTerminals.close("s1", ids[0]).ok()
        assertTrue(ptys[0].stopped)
        open()
    }

    @Test
    fun `the app-wide limit counts every session`() {
        repeat(AgentTerminals.MAX_TOTAL) { open(session = "s${it / AgentTerminals.MAX_PER_SESSION}") }
        val o = AgentTerminals.open("other", "other", null, null, null)
        assertTrue(o is OpenOutcome.LimitReached && !o.sessionLimit)
    }

    @Test
    fun `an exited terminal reports its final output and is pruned once read`() = runBlocking {
        val id = open()
        val pty = ptys.single()
        pty.status = Status.RUNNING
        pty.print("bye\r\n[Process exited: exit code 0]\r\n")
        pty.status = Status.EXITED
        val r = AgentTerminals.read("s1", id, 1_000).ok()
        assertEquals(Status.EXITED, r.info.status)
        assertTrue(r.output.text.contains("[Process exited"))
        assertTrue(AgentTerminals.send("s1", id, "x", null, true) is Outcome.Error)
        // Read, exited: no longer counts and is dropped on the next open.
        open()
        assertFalse(AgentTerminals.list("s1").any { it.id == id })
    }

    @Test
    fun `another session cannot reach a terminal`() {
        val id = open(session = "s1")
        assertTrue(AgentTerminals.send("s2", id, "rm -rf /", null, true) is Outcome.Error)
        assertTrue(AgentTerminals.close("s2", id) is Outcome.Error)
        assertTrue(ptys.single().written.isEmpty())
        assertFalse(ptys.single().stopped)
    }

    @Test
    fun `ending the session stops its terminals only`() {
        open(session = "s1")
        open(session = "s2")
        AgentTerminals.sessionDidTerminate("s1")
        assertTrue(ptys[0].stopped)
        assertFalse(ptys[1].stopped)
        assertTrue(AgentTerminals.list("s1").isEmpty())
    }

    @Test
    fun `a first command is typed only after the shell is up and its prelude ran`() = runBlocking {
        val id = open(command = "htop")
        val pty = ptys.single()
        Thread.sleep(150)
        assertTrue("nothing typed while booting", pty.written.isEmpty())
        assertTrue(AgentTerminals.list("s1").single().command == "htop")
        pty.status = Status.RUNNING
        val deadline = System.currentTimeMillis() + 5_000
        while (pty.written.isEmpty() && System.currentTimeMillis() < deadline) Thread.sleep(20)
        assertEquals(listOf("htop\r"), pty.written.toList())
        assertNotNull(AgentTerminals.read("s1", id, 0).ok())
    }

    @Test
    fun `sizes and waits are clamped`() {
        assertEquals(AgentTerminals.COLS_RANGE.first, AgentTerminals.clampCols(1))
        assertEquals(AgentTerminals.ROWS_RANGE.last, AgentTerminals.clampRows(10_000))
        assertEquals(AgentTerminals.DEFAULT_COLS, AgentTerminals.clampCols(null))
        assertEquals(AgentTerminals.MAX_READ_WAIT_MS, AgentTerminals.clampWait(Long.MAX_VALUE))
        assertEquals(0L, AgentTerminals.clampWait(-1))
    }
}
