// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.hostbridge

import org.json.JSONArray
import org.json.JSONObject
import java.io.File

/**
 * The host's readable `/proc`, for `minis-ps` and `/run/minis-proc.json`.
 * Android mounts /proc with hidepid, so this app sees only its own uid's
 * processes: the app itself, proot and everything running in the sandbox.
 * It never walks the rootfs.
 *
 * Everything here takes the proc root and the own pid/uid as parameters, so
 * it is unit tested against a fake /proc tree; [ProcfsSnapshotAndroid]
 * supplies the real values.
 */
object ProcfsSnapshot {

    const val MAX_PROCS = 256
    private const val MAX_CMDLINE = 200

    data class ProcInfo(
        val pid: Int,
        val ppid: Int?,
        val state: String?,
        val comm: String,
        val cmdline: String,
        val uid: Int?,
        val rssKb: Long?,
    )

    /** `comm` from /proc/<pid>/stat: between the first '(' and the LAST ')' (comm may contain ')'). */
    fun parseStatComm(stat: String): String? {
        val i = stat.indexOf('(')
        val j = stat.lastIndexOf(')')
        if (i < 0 || j <= i) return null
        return stat.substring(i + 1, j)
    }

    /** (state, ppid) from the fields after comm in /proc/<pid>/stat. */
    fun parseStatStatePpid(stat: String): Pair<String?, Int?> {
        val j = stat.lastIndexOf(')')
        if (j < 0) return null to null
        val rest = stat.substring(j + 1).trim().split(Regex("\\s+"))
        return rest.getOrNull(0) to rest.getOrNull(1)?.toIntOrNull()
    }

    /** Real uid from /proc/<pid>/status. */
    fun parseStatusUid(status: String): Int? {
        val line = status.lineSequence().firstOrNull { it.startsWith("Uid:") } ?: return null
        return line.substringAfter("Uid:").trim().split(Regex("\\s+")).firstOrNull()?.toIntOrNull()
    }

    /** VmRSS in kB from /proc/<pid>/status (absent for kernel threads). */
    fun parseStatusRssKb(status: String): Long? {
        val line = status.lineSequence().firstOrNull { it.startsWith("VmRSS:") } ?: return null
        return line.substringAfter("VmRSS:").trim().split(Regex("\\s+")).firstOrNull()?.toLongOrNull()
    }

    /** /proc/<pid>/cmdline: NUL-separated argv, shown space-separated and cut. */
    fun formatCmdline(raw: ByteArray): String =
        raw.toString(Charsets.UTF_8).replace('\u0000', ' ').trim().take(MAX_CMDLINE)

    fun listReadable(procRoot: File = File("/proc")): List<ProcInfo> {
        val dirs = procRoot.listFiles() ?: return emptyList()
        val pids = dirs.mapNotNull { d -> d.name.toIntOrNull()?.let { it to d } }.sortedBy { it.first }
        val out = ArrayList<ProcInfo>(64)
        for ((pid, dir) in pids) {
            if (out.size >= MAX_PROCS) break
            val stat = runCatching { File(dir, "stat").readText() }.getOrNull() ?: continue
            val comm = parseStatComm(stat) ?: continue
            val (state, ppid) = parseStatStatePpid(stat)
            val cmdline = runCatching { formatCmdline(File(dir, "cmdline").readBytes()) }.getOrDefault("")
            val status = runCatching { File(dir, "status").readText() }.getOrNull()
            out += ProcInfo(
                pid = pid,
                ppid = ppid,
                state = state,
                comm = comm,
                cmdline = cmdline,
                uid = status?.let(::parseStatusUid),
                rssKb = status?.let(::parseStatusRssKb),
            )
        }
        return out
    }

    fun toJson(procs: List<ProcInfo>, selfPid: Int, selfUid: Int, timestampMs: Long): JSONObject {
        val arr = JSONArray()
        for (p in procs) {
            arr.put(
                JSONObject()
                    .put("pid", p.pid)
                    .put("ppid", p.ppid ?: JSONObject.NULL)
                    .put("state", p.state ?: JSONObject.NULL)
                    .put("comm", p.comm)
                    .put("cmdline", p.cmdline)
                    .put("uid", p.uid ?: JSONObject.NULL)
                    .put("rss_kb", p.rssKb ?: JSONObject.NULL),
            )
        }
        return JSONObject()
            .put("timestamp_ms", timestampMs)
            .put("self_pid", selfPid)
            .put("self_uid", selfUid)
            .put("hidepid", "other apps' processes are invisible on Android")
            .put("readable_count", procs.size)
            .put("truncated", procs.size >= MAX_PROCS)
            .put("processes", arr)
    }

    /** `minis-ps` table: PID PPID S UID RSS(kB) COMM CMDLINE, tab separated. */
    fun table(procs: List<ProcInfo>, selfPid: Int): String {
        val sb = StringBuilder("PID\tPPID\tS\tUID\tRSS_KB\tCOMM\tCMDLINE\n")
        for (p in procs) {
            sb.append(p.pid).append('\t')
                .append(p.ppid ?: "-").append('\t')
                .append(p.state ?: "-").append('\t')
                .append(p.uid ?: "-").append('\t')
                .append(p.rssKb ?: "-").append('\t')
                .append(p.comm).append('\t')
                .append(if (p.pid == selfPid) "${p.cmdline} [Minis app]" else p.cmdline)
                .append('\n')
        }
        return sb.toString()
    }
}

/** The real pid/uid and /proc for [ProcfsSnapshot]. */
object ProcfsSnapshotAndroid {
    fun snapshot(): JSONObject = ProcfsSnapshot.toJson(
        ProcfsSnapshot.listReadable(),
        android.os.Process.myPid(),
        android.os.Process.myUid(),
        System.currentTimeMillis(),
    )

    fun table(): String = ProcfsSnapshot.table(ProcfsSnapshot.listReadable(), android.os.Process.myPid())
}
