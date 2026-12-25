package com.openminis.app.tools

import com.openminis.app.sandbox.terminals.AgentTerminals
import com.openminis.app.sandbox.terminals.TerminalTranscript
import com.openminis.app.tools.AgentTerminalTool.Parsed
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** [T-agent-terminal] agent_terminal argument validation and the read reply. */
class AgentTerminalToolTest {

    private fun parse(json: String) = AgentTerminalTool.parse(json)
    private fun invalid(json: String): String = (parse(json) as? Parsed.Invalid)?.message ?: error("expected Invalid for $json")

    @Test
    fun `actions on a terminal need its id`() {
        for (a in listOf("send", "read", "snapshot", "signal", "resize", "close")) {
            assertTrue(a, invalid("""{"action":"$a","text":"x"}""").contains("terminal_id is required"))
        }
        assertEquals(Parsed.ListTerminals, parse("""{"action":"list"}"""))
    }

    @Test
    fun `open takes an optional command and size`() {
        assertEquals(Parsed.Open(null, null, null), parse("""{"action":"open","command":"  "}"""))
        assertEquals(Parsed.Open("python3", 120, 40), parse("""{"action":"open","command":"python3","cols":120,"rows":"40"}"""))
    }

    @Test
    fun `send presses enter after plain text by default, not after keys or a trailing newline`() {
        assertEquals(Parsed.Send("t", "ls", null, true), parse("""{"action":"send","terminal_id":"t","text":"ls"}"""))
        assertEquals(Parsed.Send("t", "", "up", false), parse("""{"action":"send","terminal_id":"t","keys":"up"}"""))
        assertEquals(Parsed.Send("t", "ls\n", null, false), parse("""{"action":"send","terminal_id":"t","text":"ls\n"}"""))
        assertEquals(Parsed.Send("t", "y", null, false), parse("""{"action":"send","terminal_id":"t","text":"y","press_enter":false}"""))
        assertEquals(Parsed.Send("t", "", null, true), parse("""{"action":"send","terminal_id":"t","press_enter":"true"}"""))
        assertTrue(invalid("""{"action":"send","terminal_id":"t"}""").contains("needs text"))
        assertTrue(invalid("""{"action":"send","terminal_id":"t","text":"x","press_enter":"maybe"}""").contains("press_enter"))
    }

    @Test
    fun `signal, resize and read validate their own arguments`() {
        assertTrue(invalid("""{"action":"signal","terminal_id":"t"}""").contains("signal is required"))
        assertTrue(invalid("""{"action":"resize","terminal_id":"t"}""").contains("cols and/or rows"))
        assertEquals(Parsed.Resize("t", 80, null), parse("""{"action":"resize","terminal_id":"t","cols":80}"""))
        assertEquals(Parsed.Read("t", AgentTerminals.DEFAULT_READ_WAIT_MS), parse("""{"action":"read","terminal_id":"t"}"""))
        assertEquals(Parsed.Read("t", AgentTerminals.MAX_READ_WAIT_MS), parse("""{"action":"read","terminal_id":"t","wait_ms":999999}"""))
        assertEquals(Parsed.Snapshot("t", AgentTerminals.MAX_SCROLLBACK_LINES), parse("""{"action":"snapshot","terminal_id":"t","scrollback_lines":1e9}"""))
    }

    @Test
    fun `unknown actions are explained`() {
        assertTrue(invalid("""{"action":"exec"}""").contains("unknown action 'exec'"))
        assertTrue(invalid("""{}""").contains("action is required"))
    }

    private fun info(status: AgentTerminals.Status) = AgentTerminals.Info(
        id = "term_1", status = status, cols = 80, rows = 24, createdAtMs = 0, lastActivityMs = 0, command = null, unread = false,
    )

    @Test
    fun `a quiet read explains why it is empty`() {
        val json = AgentTerminalTool.readJson(
            AgentTerminals.ReadResult(info(AgentTerminals.Status.RUNNING), TerminalTranscript.Read("", 0, 0), null, false, false),
            1_000,
        )
        assertEquals("", json.getString("new_output"))
        assertTrue(json.getString("note").contains("waiting for input"))
    }

    @Test
    fun `a tui read carries the screen, an exited one says it is final`() {
        val tui = AgentTerminalTool.readJson(
            AgentTerminals.ReadResult(info(AgentTerminals.Status.RUNNING), TerminalTranscript.Read("", 0, 0), "top", false, false),
            1_000,
        )
        assertEquals("top", tui.getString("screen"))
        assertFalse(tui.has("new_output"))
        val done = AgentTerminalTool.readJson(
            AgentTerminals.ReadResult(info(AgentTerminals.Status.EXITED), TerminalTranscript.Read("bye", 5, 0), null, false, false),
            1_000,
        )
        assertTrue(done.getString("note").contains("final output"))
        assertTrue(done.getString("truncated").contains("5 chars"))
    }

    @Test
    fun `the schema covers every action`() {
        val def = AgentTerminalTool.definition()
        assertEquals(AgentTerminalTool.ACTIONS, def.parameters.getValue("action").enumValues)
        assertEquals(def.parameters.keys, def.propertyOrdering!!.toSet())
    }
}
