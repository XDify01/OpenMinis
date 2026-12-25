package com.openminis.app.sandbox.jobs

import java.io.File
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** [T-agent-bg-jobs] The bounded ring and the capped spill file behind background_job output. */
class JobOutputBufferTest {

    @Test
    fun `the ring keeps the newest lines and counts what it dropped`() {
        val b = JobOutputBuffer(maxTailLines = 3)
        (1..5).forEach { b.appendLine("line $it") }
        val t = b.tail(10)
        assertEquals("line 3\nline 4\nline 5", t.text)
        assertEquals(3, t.shownLines)
        assertEquals(2L, t.omittedLines)
        assertEquals(5L, b.totalLines)
    }

    @Test
    fun `the ring is also bounded by characters, but always keeps the last line`() {
        val b = JobOutputBuffer(maxTailLines = 100, maxTailChars = 10)
        b.appendLine("aaaaaa")
        b.appendLine("bbbbbb")
        assertEquals("bbbbbb", b.tail(10).text)
        b.appendLine("c".repeat(50))
        assertEquals("c".repeat(50), b.tail(10).text)
    }

    @Test
    fun `asking for fewer lines than held shows the newest`() {
        val b = JobOutputBuffer()
        (1..4).forEach { b.appendLine("$it") }
        val t = b.tail(2)
        assertEquals("3\n4", t.text)
        assertEquals(2L, t.omittedLines)
    }

    @Test
    fun `lines are cleaned of colour codes and progress overwrites, indentation kept`() {
        val b = JobOutputBuffer()
        b.appendLine("\u001b[32m  OK\u001b[0m")
        b.appendLine("Downloading 10%\r\u001b[KDownloading 100%")
        assertEquals("  OK\nDownloading 100%", b.tail(10).text)
    }

    @Test
    fun `the spill file stops at its cap with one note, the ring keeps following`() {
        val dir = Files.createTempDirectory("spill").toFile()
        try {
            val file = File(dir, "jobs/job_x.log")
            val b = JobOutputBuffer(spillFile = file, maxSpillBytes = 20)
            b.appendLine("0123456789") // 11 bytes
            b.appendLine("abcdefghij") // would make 22: capped here
            b.appendLine("after cap")
            b.close()
            val text = file.readText()
            assertTrue(text.startsWith("0123456789\n"))
            assertTrue(text.contains("log file capped"))
            assertFalse(text.contains("abcdefghij"))
            assertFalse(text.contains("after cap"))
            assertTrue(b.spillCapped)
            assertEquals("after cap", b.tail(1).text)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `an unwritable spill path keeps output in memory`() {
        val dir = Files.createTempDirectory("spill").toFile()
        try {
            val blocker = File(dir, "file").apply { writeText("x") }
            val b = JobOutputBuffer(spillFile = File(blocker, "sub/job.log"))
            b.appendLine("still here")
            assertEquals("still here", b.tail(1).text)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `an empty buffer has an empty tail`() {
        val t = JobOutputBuffer().tail(5)
        assertEquals("", t.text)
        assertEquals(0L, t.omittedLines)
    }
}
