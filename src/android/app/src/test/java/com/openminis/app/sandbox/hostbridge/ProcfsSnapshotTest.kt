package com.openminis.app.sandbox.hostbridge

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

/** minis-ps and /run/minis-proc.json against a fake /proc tree. */
class ProcfsSnapshotTest {

    @get:Rule val tmp = TemporaryFolder()

    private fun proc(root: File, pid: Int, comm: String, ppid: Int, cmd: String?, uid: Int?, rss: Long?) {
        val d = File(root, pid.toString()).also { it.mkdirs() }
        File(d, "stat").writeText("$pid ($comm) S $ppid 1 1 0 -1")
        if (cmd != null) File(d, "cmdline").writeBytes(cmd.replace(' ', '\u0000').toByteArray() + 0)
        val status = buildString {
            append("Name:\t$comm\n")
            if (uid != null) append("Uid:\t$uid\t$uid\t$uid\t$uid\n")
            if (rss != null) append("VmRSS:\t   $rss kB\n")
        }
        File(d, "status").writeText(status)
    }

    @Test fun `stat parsing takes comm up to the last paren`() {
        assertEquals("a) b", ProcfsSnapshot.parseStatComm("12 (a) b) R 1 2"))
        assertEquals("R" to 1, ProcfsSnapshot.parseStatStatePpid("12 (a) b) R 1 2"))
        assertNull(ProcfsSnapshot.parseStatComm("garbage"))
    }

    @Test fun `status parsing`() {
        assertEquals(10123, ProcfsSnapshot.parseStatusUid("Name:\tx\nUid:\t10123\t10123\t10123\t10123\n"))
        assertEquals(2048L, ProcfsSnapshot.parseStatusRssKb("VmRSS:\t    2048 kB\n"))
        assertNull(ProcfsSnapshot.parseStatusUid("Name: x"))
        assertNull(ProcfsSnapshot.parseStatusRssKb("Name: x"))
    }

    @Test fun `cmdline is space separated and cut`() {
        assertEquals("python3 -m http.server", ProcfsSnapshot.formatCmdline("python3\u0000-m\u0000http.server\u0000".toByteArray()))
        assertEquals(200, ProcfsSnapshot.formatCmdline("x".repeat(500).toByteArray()).length)
    }

    @Test fun `listing skips non-pids and unreadable entries, sorted by pid`() {
        val root = tmp.newFolder("proc")
        proc(root, 300, "proot", 100, "proot -0 /bin/sh", 10123, 4096)
        proc(root, 100, "com.openminis.app", 1, "com.openminis.app", 10123, 200000)
        proc(root, 200, "kworker", 2, null, null, null)
        File(root, "self").mkdirs()
        File(root, "999").mkdirs() // vanished: no stat
        val list = ProcfsSnapshot.listReadable(root)
        assertEquals(listOf(100, 200, 300), list.map { it.pid })
        assertEquals(ProcfsSnapshot.ProcInfo(300, 100, "S", "proot", "proot -0 /bin/sh", 10123, 4096), list[2])
        assertEquals("", list[1].cmdline)
        assertNull(list[1].uid)
    }

    @Test fun `table and json`() {
        val root = tmp.newFolder("proc2")
        proc(root, 100, "app", 1, "com.openminis.app", 10123, 5)
        proc(root, 101, "sh", 100, "/bin/sh", 10123, null)
        val list = ProcfsSnapshot.listReadable(root)
        val table = ProcfsSnapshot.table(list, selfPid = 100).lines()
        assertEquals("PID\tPPID\tS\tUID\tRSS_KB\tCOMM\tCMDLINE", table[0])
        assertEquals("100\t1\tS\t10123\t5\tapp\tcom.openminis.app [Minis app]", table[1])
        assertEquals("101\t100\tS\t10123\t-\tsh\t/bin/sh", table[2])
        val json = ProcfsSnapshot.toJson(list, 100, 10123, 42L)
        assertEquals(2, json.getInt("readable_count"))
        assertEquals(42L, json.getLong("timestamp_ms"))
        assertEquals(false, json.getBoolean("truncated"))
        assertEquals("sh", json.getJSONArray("processes").getJSONObject(1).getString("comm"))
        assertTrue(json.getJSONArray("processes").getJSONObject(1).isNull("rss_kb"))
    }

    @Test fun `listing stops at the cap`() {
        val root = tmp.newFolder("proc3")
        repeat(ProcfsSnapshot.MAX_PROCS + 5) { proc(root, 1000 + it, "p", 1, "p", 1, 1) }
        assertEquals(ProcfsSnapshot.MAX_PROCS, ProcfsSnapshot.listReadable(root).size)
    }

    @Test fun `missing proc root is empty`() {
        assertTrue(ProcfsSnapshot.listReadable(File(tmp.root, "absent")).isEmpty())
    }
}
