// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.offload

import com.openminis.app.sandbox.NativeOffloadHandler
import com.openminis.app.sandbox.NativeOffloadRequest
import com.openminis.app.sandbox.NativeOffloadResult
import com.openminis.app.sandbox.hostbridge.ProcfsSnapshotAndroid
import org.json.JSONObject

/** `minis-ps` - the processes this app can see under Android's hidepid, from the host side. */
class ProcfsOffloadHandler : NativeOffloadHandler {
    override fun handle(request: NativeOffloadRequest): NativeOffloadResult {
        val args = OffloadArgs(request.argv.drop(1))
        if (args.hasFlag("h", "help")) return NativeOffloadResult(0, HELP)
        val sub = args.positional.firstOrNull() ?: if (args.hasFlag("json")) "json" else "table"
        return try {
            when (sub) {
                "json" -> NativeOffloadResult(
                    0,
                    OffloadOutput.formatBody(ProcfsSnapshotAndroid.snapshot().toString(2), args) + "\n",
                )
                "table", "ps" -> NativeOffloadResult(0, ProcfsSnapshotAndroid.table())
                else -> NativeOffloadResult(2, "minis-ps: unknown subcommand '$sub'\n$HELP")
            }
        } catch (e: Throwable) {
            val body = JSONObject().put("error", "internal").put("message", e.message ?: "unknown").toString()
            NativeOffloadResult(1, OffloadOutput.formatBody(body, args) + "\n")
        }
    }

    companion object {
        private const val HELP = """minis-ps — processes visible to Minis (Android hidepid)

Usage:
  minis-ps [table]     PID PPID S UID RSS_KB COMM CMDLINE (tab separated)
  minis-ps json        The same as JSON (also: --json)
  cat /run/minis-proc.json   Snapshot refreshed every minute and on each event

Notes:
  - Android hides other apps' processes, so this lists the Minis app, proot
    and everything running in the sandbox (at most 256).
  - Inside the sandbox ps/top read the same /proc; minis-ps also marks the
    app's own process and works when procps is not installed.
"""
    }
}
