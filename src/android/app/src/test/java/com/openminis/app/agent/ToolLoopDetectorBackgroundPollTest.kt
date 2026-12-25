package com.openminis.app.agent

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * [T-agent-bg-jobs] Checking on a background job or reading an agent terminal
 * repeats the same arguments by design; it is judged as polling (frozen
 * results), never as a generic repeat while the output keeps changing.
 */
class ToolLoopDetectorBackgroundPollTest {

    private val output = mapOf("action" to "output", "job_id" to "job_1")

    @Test
    fun `progressing job output is never flagged`() {
        val detector = ToolLoopDetector()
        repeat(25) { i ->
            assertEquals(Level.NONE, detector.check("background_job", output).level)
            val post = detector.record("background_job", output, result = "line $i", errorMessage = null)
            assertEquals("call ${i + 1}", Level.NONE, post.level)
        }
    }

    @Test
    fun `frozen terminal reads get the polling warning, not the generic one`() {
        val detector = ToolLoopDetector()
        val read = mapOf("action" to "read", "terminal_id" to "term_1")
        var warned = false
        repeat(12) {
            detector.check("agent_terminal", read)
            val post = detector.record("agent_terminal", read, result = "same", errorMessage = null)
            if (post.level == Level.WARNING) {
                warned = true
                assertTrue(post.message!!, post.message!!.contains("Stop polling"))
            }
        }
        assertTrue(warned)
    }

    @Test
    fun `starting jobs stays under the generic rule`() {
        val detector = ToolLoopDetector()
        val start = mapOf("action" to "start", "command" to "make")
        var warning: String? = null
        repeat(10) {
            detector.check("background_job", start)
            val post = detector.record("background_job", start, result = "started $it", errorMessage = null)
            if (post.level == Level.WARNING) warning = post.message
        }
        assertTrue(warning?.contains("identical arguments") == true)
    }
}
