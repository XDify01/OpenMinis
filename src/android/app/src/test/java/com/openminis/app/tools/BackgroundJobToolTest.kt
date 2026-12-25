package com.openminis.app.tools

import com.openminis.app.sandbox.jobs.BackgroundJobRegistry
import com.openminis.app.sandbox.jobs.JobOutputBuffer
import com.openminis.app.tools.BackgroundJobTool.Parsed
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** [T-agent-bg-jobs] background_job argument validation, schema and rendering. */
class BackgroundJobToolTest {

    private fun invalid(json: String): String =
        (BackgroundJobTool.parse(json) as? Parsed.Invalid)?.message ?: error("expected Invalid for $json")

    @Test
    fun `start needs a command and an absolute workdir`() {
        assertTrue(invalid("""{"action":"start"}""").contains("command is required"))
        assertTrue(invalid("""{"action":"start","command":"   "}""").contains("command is required"))
        assertTrue(invalid("""{"action":"start","command":"make","workdir":"proj"}""").contains("absolute"))
        val p = BackgroundJobTool.parse("""{"action":"start","command":"make","workdir":" /w/p "}""") as Parsed.Start
        assertEquals("make", p.command)
        assertEquals("/w/p", p.workdir)
        assertEquals(BackgroundJobRegistry.DEFAULT_TIMEOUT_MS, p.timeoutMs)
    }

    @Test
    fun `timeout is seconds, accepted as a number or a numeric string, and clamped`() {
        fun timeout(v: String) = (BackgroundJobTool.parse("""{"action":"start","command":"x","timeout":$v}""") as Parsed.Start).timeoutMs
        assertEquals(600_000L, timeout("600"))
        assertEquals(600_000L, timeout("\"600\""))
        assertEquals(BackgroundJobRegistry.MIN_TIMEOUT_MS, timeout("1"))
        assertEquals(BackgroundJobRegistry.MAX_TIMEOUT_MS, timeout("999999"))
        assertEquals(BackgroundJobRegistry.DEFAULT_TIMEOUT_MS, timeout("0"))
        assertEquals(BackgroundJobRegistry.DEFAULT_TIMEOUT_MS, timeout("\"soon\""))
    }

    @Test
    fun `follow-up actions need a job id`() {
        for (a in listOf("output", "wait", "kill")) {
            assertTrue(invalid("""{"action":"$a"}""").contains("job_id is required"))
        }
        assertEquals(Parsed.ListJobs, BackgroundJobTool.parse("""{"action":"LIST"}"""))
    }

    @Test
    fun `tail and wait are defaulted and clamped`() {
        val o = BackgroundJobTool.parse("""{"action":"output","job_id":"job_1"}""") as Parsed.Output
        assertEquals(BackgroundJobRegistry.DEFAULT_TAIL_LINES, o.tailLines)
        val big = BackgroundJobTool.parse("""{"action":"output","job_id":"job_1","tail_lines":"99999"}""") as Parsed.Output
        assertEquals(BackgroundJobRegistry.MAX_TAIL_LINES, big.tailLines)
        val w = BackgroundJobTool.parse("""{"action":"wait","job_id":"job_1"}""") as Parsed.Wait
        assertEquals(BackgroundJobRegistry.DEFAULT_WAIT_MS, w.waitMs)
        val long = BackgroundJobTool.parse("""{"action":"wait","job_id":"job_1","wait_seconds":100000}""") as Parsed.Wait
        assertEquals(BackgroundJobRegistry.MAX_WAIT_MS, long.waitMs)
    }

    @Test
    fun `bad json and unknown actions are explained`() {
        assertEquals("invalid JSON arguments", invalid("{not json"))
        assertTrue(invalid("""{}""").contains("action is required"))
        assertTrue(invalid("""{"action":"input"}""").contains("unknown action 'input'"))
    }

    @Test
    fun `the schema lists every action and requires only title and action`() {
        val def = BackgroundJobTool.definition()
        assertEquals("background_job", def.name)
        assertEquals(BackgroundJobTool.ACTIONS, def.parameters.getValue("action").enumValues)
        assertEquals(listOf("tool_title", "action"), def.required)
        assertEquals(def.parameters.keys, def.propertyOrdering!!.toSet())
    }

    private fun job(state: BackgroundJobRegistry.State, exit: Int? = null) = BackgroundJobRegistry.Snapshot(
        id = "job_abcdef12", command = "make", workdir = null, startedAtMs = 0, endedAtMs = if (exit != null) 65_000 else null,
        state = state, exitCode = exit, outputLines = 10, logPath = "/var/minis/offloads/jobs/job_abcdef12.log",
        timeoutMs = BackgroundJobRegistry.DEFAULT_TIMEOUT_MS,
    )

    @Test
    fun `a finished tail has a header with exit code and points at the full log`() {
        val text = BackgroundJobTool.renderTail(
            job(BackgroundJobRegistry.State.FAILED, 2),
            JobOutputBuffer.Tail("error: x", 1, 9),
            waited = true to 60_000L,
        )
        assertTrue(text.startsWith("Job job_abcdef12 [FAILED, exit 2, 1m05s]\n"))
        assertTrue(text.contains("9 earlier line(s) not shown; full log: /var/minis/offloads/jobs/job_abcdef12.log"))
        assertTrue(text.endsWith("error: x"))
        assertFalse(text.contains("still running"))
    }

    @Test
    fun `a running job says so, and a wait that ran out says how long it waited`() {
        val text = BackgroundJobTool.renderTail(
            job(BackgroundJobRegistry.State.RUNNING),
            JobOutputBuffer.Tail("", 0, 0),
            waited = false to 30_000L,
            nowMs = 5_000,
        )
        assertTrue(text.startsWith("Job job_abcdef12 [RUNNING, 5s] - still running after waiting 30s\n"))
        assertTrue(text.contains("(no output yet)"))
        assertTrue(text.contains("check again with action=output or action=wait"))
    }
}
