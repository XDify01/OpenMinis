package com.openminis.app.sandbox.jobs

import com.openminis.app.sandbox.jobs.BackgroundJobRegistry.KillOutcome
import com.openminis.app.sandbox.jobs.BackgroundJobRegistry.Lookup
import com.openminis.app.sandbox.jobs.BackgroundJobRegistry.OutputOutcome
import com.openminis.app.sandbox.jobs.BackgroundJobRegistry.StartOutcome
import com.openminis.app.sandbox.jobs.BackgroundJobRegistry.State
import com.openminis.app.sandbox.jobs.BackgroundJobRegistry.WaitOutcome
import java.io.File
import java.nio.file.Files
import java.util.concurrent.ConcurrentHashMap
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/**
 * [T-agent-bg-jobs] BackgroundJobRegistry bookkeeping with a fake runner: no
 * process is ever spawned. A fake job runs until the test finishes it.
 */
class BackgroundJobRegistryTest {

    /** One fake job: the test feeds lines and decides when and how it exits. */
    private class FakeJob(val spec: BackgroundJobRegistry.Spec, val onLine: (String) -> Unit) : BackgroundJobRegistry.Process {
        val exit = CompletableDeferred<Int>()
        @Volatile var stopped = false
        override suspend fun await(): Int = exit.await()
        override fun stop() {
            stopped = true
            exit.complete(130)
        }
        fun print(vararg lines: String) = lines.forEach(onLine)
    }

    private val jobs = ConcurrentHashMap<String, FakeJob>()
    private lateinit var logDir: File

    @Before
    fun setUp() {
        BackgroundJobRegistry.resetForTest()
        logDir = Files.createTempDirectory("bgjobs").toFile()
        BackgroundJobRegistry.install(
            { spec, onLine -> FakeJob(spec, onLine).also { jobs[spec.jobId] = it } },
            { fs, id -> BackgroundJobRegistry.LogLocation(File(logDir, "$fs/$id.log"), "/var/minis/offloads/jobs/$id.log") },
        )
    }

    @After
    fun tearDown() {
        BackgroundJobRegistry.resetForTest()
        logDir.deleteRecursively()
    }

    private fun start(session: String = "s1", command: String = "make", fs: String = session): BackgroundJobRegistry.Snapshot {
        val o = BackgroundJobRegistry.start(session, fs, command, null)
        assertTrue("expected Started, got $o", o is StartOutcome.Started)
        return (o as StartOutcome.Started).job
    }

    private fun awaitState(session: String, id: String, state: State) = runBlocking {
        withTimeout(2_000) {
            while ((BackgroundJobRegistry.find(session, id) as Lookup.Found).job.state != state) kotlinx.coroutines.delay(5)
        }
    }

    @Test
    fun `start returns a running job at once and its output can be tailed`() {
        val job = start(command = "  make -j4  ")
        assertEquals(State.RUNNING, job.state)
        assertEquals("make -j4", job.command)
        assertTrue(job.id.matches(Regex("job_[0-9a-f]{8}")))
        assertEquals("/var/minis/offloads/jobs/${job.id}.log", job.logPath)

        jobs.getValue(job.id).print("one", "two", "three")
        val out = BackgroundJobRegistry.output("s1", job.id, 2) as OutputOutcome.Output
        assertEquals("two\nthree", out.tail.text)
        assertEquals(1L, out.tail.omittedLines)
        assertEquals(State.RUNNING, out.job.state)
    }

    @Test
    fun `exit codes map to completed and failed, and the log file has the output`() {
        val ok = start()
        val bad = start()
        jobs.getValue(ok.id).print("built")
        jobs.getValue(ok.id).exit.complete(0)
        jobs.getValue(bad.id).exit.complete(2)
        awaitState("s1", ok.id, State.COMPLETED)
        awaitState("s1", bad.id, State.FAILED)
        assertEquals(2, (BackgroundJobRegistry.find("s1", bad.id) as Lookup.Found).job.exitCode)
        assertEquals("built\n", File(logDir, "s1/${ok.id}.log").readText())
    }

    @Test
    fun `kill stops the process and reports KILLED, a second kill is idempotent`() = runBlocking {
        val job = start()
        val first = BackgroundJobRegistry.kill("s1", job.id)
        assertTrue(first is KillOutcome.Killed)
        assertEquals(State.KILLED, (first as KillOutcome.Killed).job.state)
        assertTrue(jobs.getValue(job.id).stopped)
        assertTrue(BackgroundJobRegistry.kill("s1", job.id) is KillOutcome.AlreadyFinished)
        val out = BackgroundJobRegistry.output("s1", job.id, 5) as OutputOutcome.Output
        assertTrue(out.tail.text.endsWith("[Minis] job killed"))
    }

    @Test
    fun `another session cannot see or kill a job`() = runBlocking {
        val job = start(session = "s1")
        assertEquals(Lookup.NotFound, BackgroundJobRegistry.find("s2", job.id))
        assertEquals(KillOutcome.NotFound, BackgroundJobRegistry.kill("s2", job.id))
        assertTrue(BackgroundJobRegistry.list("s2").isEmpty())
        assertFalse(jobs.getValue(job.id).stopped)
    }

    @Test
    fun `a unique prefix resolves, a short or shared one does not`() {
        val job = start()
        assertTrue(BackgroundJobRegistry.find("s1", job.id.take(8)) is Lookup.Found)
        // Below the floor: refused even though it is unique.
        assertEquals(Lookup.NotFound, BackgroundJobRegistry.find("s1", "job"))
        start()
        assertTrue(BackgroundJobRegistry.find("s1", "job_") is Lookup.Ambiguous)
    }

    @Test
    fun `the per-session cap refuses a start and finished jobs free their slot`() {
        val running = (1..BackgroundJobRegistry.MAX_RUNNING_PER_SESSION).map { start() }
        val refused = BackgroundJobRegistry.start("s1", "s1", "one more", null)
        assertEquals(StartOutcome.SessionLimit(BackgroundJobRegistry.MAX_RUNNING_PER_SESSION), refused)
        jobs.getValue(running[0].id).exit.complete(0)
        awaitState("s1", running[0].id, State.COMPLETED)
        start()
    }

    @Test
    fun `the app-wide cap counts every session`() {
        var n = 0
        while (n < BackgroundJobRegistry.MAX_RUNNING_TOTAL) {
            start(session = "s${n / BackgroundJobRegistry.MAX_RUNNING_PER_SESSION}")
            n++
        }
        val o = BackgroundJobRegistry.start("fresh", "fresh", "x", null)
        assertEquals(StartOutcome.GlobalLimit(BackgroundJobRegistry.MAX_RUNNING_TOTAL), o)
    }

    @Test
    fun `wait returns as soon as the job ends, or reports it still running`() = runBlocking {
        val job = start()
        val notYet = BackgroundJobRegistry.wait("s1", job.id, 50) as WaitOutcome.Done
        assertFalse(notYet.finished)
        assertEquals(State.RUNNING, notYet.job.state)

        val fake = jobs.getValue(job.id)
        kotlin.concurrent.thread { Thread.sleep(50); fake.print("done"); fake.exit.complete(0) }
        val t0 = System.currentTimeMillis()
        val done = BackgroundJobRegistry.wait("s1", job.id, 5_000) as WaitOutcome.Done
        assertTrue(done.finished)
        assertTrue("returned early", System.currentTimeMillis() - t0 < 2_000)
        assertEquals(State.COMPLETED, done.job.state)
        assertEquals("done", done.tail.text)
    }

    @Test
    fun `a finished job is announced once, unless the agent already looked at it`() {
        val a = start(command = "make all")
        val b = start(command = "pytest")
        assertNull(BackgroundJobRegistry.drainFinishedNote("s1"))
        jobs.getValue(a.id).exit.complete(0)
        jobs.getValue(b.id).exit.complete(1)
        awaitState("s1", a.id, State.COMPLETED)
        awaitState("s1", b.id, State.FAILED)
        // The agent read b's output itself: only a is owed.
        BackgroundJobRegistry.output("s1", b.id, 10)
        val note = BackgroundJobRegistry.drainFinishedNote("s1")
        assertNotNull(note)
        assertTrue(note!!.startsWith("<system-reminder>A background job ended"))
        assertTrue(note.contains("${a.id} COMPLETED (exit 0)"))
        assertFalse(note.contains(b.id))
        assertNull("reported once", BackgroundJobRegistry.drainFinishedNote("s1"))
    }

    @Test
    fun `ending the session kills its running jobs and forgets them`() {
        val job = start()
        val other = start(session = "s2")
        BackgroundJobRegistry.sessionDidTerminate("s1")
        assertTrue(jobs.getValue(job.id).stopped)
        assertFalse(jobs.getValue(other.id).stopped)
        assertTrue(BackgroundJobRegistry.list("s1").isEmpty())
        assertEquals(1, BackgroundJobRegistry.list("s2").size)
    }

    @Test
    fun `history keeps running jobs and drops the oldest finished ones`() {
        val first = start()
        jobs.getValue(first.id).exit.complete(0)
        awaitState("s1", first.id, State.COMPLETED)
        repeat(BackgroundJobRegistry.MAX_HISTORY_PER_SESSION) { i ->
            val j = start()
            if (i < BackgroundJobRegistry.MAX_HISTORY_PER_SESSION - 1) {
                jobs.getValue(j.id).exit.complete(0)
                awaitState("s1", j.id, State.COMPLETED)
            }
        }
        val ids = BackgroundJobRegistry.list("s1").map { it.id }
        assertEquals(BackgroundJobRegistry.MAX_HISTORY_PER_SESSION, ids.size)
        assertFalse("oldest finished job trimmed", first.id in ids)
    }

    @Test
    fun `without a runner start says so`() {
        BackgroundJobRegistry.resetForTest()
        assertEquals(StartOutcome.NoRunner, BackgroundJobRegistry.start("s1", "s1", "make", null))
    }

    @Test
    fun `a runner that throws fails the start and leaves a failed record`() {
        BackgroundJobRegistry.resetForTest()
        BackgroundJobRegistry.install({ _, _ -> error("no proot") })
        val o = BackgroundJobRegistry.start("s1", "s1", "make", null)
        assertTrue(o is StartOutcome.Failed)
        assertEquals(State.FAILED, BackgroundJobRegistry.list("s1").single().state)
    }

    @Test
    fun `exit 124 is a timeout only when the job used its whole budget`() {
        val budget = 60_000L
        assertEquals(State.TIMED_OUT, BackgroundJobRegistry.stateFor(124, false, budget, budget))
        assertEquals(State.FAILED, BackgroundJobRegistry.stateFor(124, false, 5_000, budget))
        assertEquals(State.KILLED, BackgroundJobRegistry.stateFor(0, true, 5_000, budget))
        assertEquals(State.COMPLETED, BackgroundJobRegistry.stateFor(0, false, 5_000, budget))
        assertEquals(State.FAILED, BackgroundJobRegistry.stateFor(-1, false, 5_000, budget))
    }

    @Test
    fun `timeouts, tails and waits are clamped`() {
        assertEquals(BackgroundJobRegistry.DEFAULT_TIMEOUT_MS, BackgroundJobRegistry.clampTimeout(0))
        assertEquals(BackgroundJobRegistry.MIN_TIMEOUT_MS, BackgroundJobRegistry.clampTimeout(1))
        assertEquals(BackgroundJobRegistry.MAX_TIMEOUT_MS, BackgroundJobRegistry.clampTimeout(Long.MAX_VALUE))
        assertEquals(1, BackgroundJobRegistry.clampTail(-5))
        assertEquals(BackgroundJobRegistry.MAX_TAIL_LINES, BackgroundJobRegistry.clampTail(1_000_000))
        assertEquals(BackgroundJobRegistry.MAX_WAIT_MS, BackgroundJobRegistry.clampWait(Long.MAX_VALUE))
    }

    @Test
    fun `durations and one-line commands render compactly`() {
        assertEquals("42s", BackgroundJobRegistry.formatDuration(42_000))
        assertEquals("3m05s", BackgroundJobRegistry.formatDuration(185_000))
        assertEquals("2h01m", BackgroundJobRegistry.formatDuration(7_260_000))
        assertEquals("a b c", BackgroundJobRegistry.oneLine("a\n  b\tc", 50))
        assertEquals("abcd…", BackgroundJobRegistry.oneLine("abcdefgh", 5))
    }

    @Test
    fun `a workdir is entered first and quoted`() {
        assertEquals("make", JobCommand.wrap("make", null))
        assertEquals("make", JobCommand.wrap("make", "  "))
        assertEquals("cd '/var/minis/workspace/it'\\''s' || exit 1\nmake", JobCommand.wrap("make", "/var/minis/workspace/it's"))
    }
}
