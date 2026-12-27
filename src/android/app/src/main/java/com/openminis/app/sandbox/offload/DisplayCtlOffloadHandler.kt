package com.openminis.app.sandbox.offload

import android.content.Context
import com.openminis.app.sandbox.NativeOffloadHandler
import com.openminis.app.sandbox.NativeOffloadRequest
import com.openminis.app.sandbox.NativeOffloadResult
import com.openminis.app.display.DisplayActivity
import com.openminis.app.display.DisplayMounts
import com.openminis.app.display.DisplaySession
import com.openminis.app.display.WaylandHost
import org.json.JSONObject

/**
 * `minis-display-ctl` - the host side of `minis-display` in the guest:
 * start or stop the Linux desktop session and report its state. Starting
 * runs the guest compositor as a background job owned by the app, so it
 * outlives the shell that asked for it.
 */
class DisplayCtlOffloadHandler(private val context: Context) : NativeOffloadHandler {
    override fun handle(request: NativeOffloadRequest): NativeOffloadResult {
        val args = OffloadArgs(request.argv.drop(1))
        if (args.hasFlag("h", "help")) return NativeOffloadResult(0, HELP)
        val app = context.applicationContext
        return when (val sub = args.positional.firstOrNull() ?: "status") {
            "status" -> ok(status())
            "start" -> {
                val st = DisplaySession.startCompositor(app, app.resources.displayMetrics.densityDpi)
                ok(status().put("started", st is DisplaySession.State.Running))
            }
            "stop" -> {
                DisplaySession.stopCompositor(app)
                ok(status().put("stopping", true))
            }
            "open" -> {
                runCatching { DisplayActivity.open(app) }
                ok(status().put("hint", "The screen opens only while OpenMinis may start activities (usually: on screen)."))
            }
            "host" -> {
                // Only the host server, without the compositor job: for `minis-display test`.
                val ok = DisplaySession.ensureHost(app)
                DisplaySession.writeSessionEnv(
                    app,
                    com.openminis.app.display.DisplaySettingsStore.load(app),
                    app.resources.displayMetrics.densityDpi,
                    1,
                )
                ok(status().put("host_started", ok))
            }
            "keymap" -> {
                // The guest wrote keymap.xkb (xkbcli compile-keymap) into the shared directory.
                val f = DisplayMounts.keymap(app)
                if (!f.isFile) return NativeOffloadResult(1, "minis-display-ctl: ${f.name} not found in the display directory\n")
                WaylandHost.reloadKeymap()
                ok(status().put("keymap_bytes", f.length()))
            }
            "logs" -> NativeOffloadResult(0, DisplaySession.recentOutput(400) + "\n")
            "stats" -> {
                WaylandHost.dumpStats()
                val text = WaylandHost.statsText()
                NativeOffloadResult(0, if (text.isBlank()) "minis-display-ctl: the display host is not running\n" else text)
            }
            "buffers" -> {
                if (!WaylandHost.running.value) {
                    return NativeOffloadResult(1, "minis-display-ctl: the display host is not running\n")
                }
                val dir = java.io.File(DisplayMounts.hostDir(app), "buffers")
                dir.mkdirs()
                dir.listFiles()?.forEach { it.delete() }
                WaylandHost.dumpBuffers(dir.absolutePath)
                // the server thread writes them; give it a moment
                val list = java.io.File(dir, "buffers.txt")
                var waited = 0
                while (!list.isFile && waited < 3000) {
                    Thread.sleep(100)
                    waited += 100
                }
                Thread.sleep(300)
                val guest = DisplayMounts.GUEST_DIR + "/buffers"
                NativeOffloadResult(
                    0,
                    (if (list.isFile) list.readText() else "minis-display-ctl: no answer from the display host yet\n") +
                        "pictures (every 4th pixel): $guest/buffer-N.png\n",
                )
            }
            else -> NativeOffloadResult(2, "minis-display-ctl: unknown subcommand '$sub'\n$HELP")
        }
    }

    private fun status(): JSONObject {
        val st = DisplaySession.state.value
        val o = JSONObject()
            .put("host_running", WaylandHost.running.value)
            .put("clients", WaylandHost.clients.value)
            .put("first_frame", WaylandHost.firstFrame.value)
            .put("socket", DisplayMounts.GUEST_DIR + "/" + DisplayMounts.SOCKET_NAME)
            .put(
                "session",
                when (st) {
                    DisplaySession.State.Stopped -> "stopped"
                    DisplaySession.State.Starting -> "starting"
                    is DisplaySession.State.Running -> "running"
                    is DisplaySession.State.Failed -> "failed"
                },
            )
        if (st is DisplaySession.State.Failed) o.put("error", st.message)
        WaylandHost.toplevels.value[0]?.let { o.put("toplevel", it.title) }
        return o
    }

    private fun ok(json: JSONObject) = NativeOffloadResult(0, json.toString(2) + "\n")

    companion object {
        private const val HELP = """minis-display-ctl — control the Linux desktop session (host side)

Usage:
  minis-display-ctl [status]   JSON: host_running, clients, session, toplevel
  minis-display-ctl host       start only the host server (for minis-display test)
  minis-display-ctl keymap     reload keymap.xkb written by the guest
  minis-display-ctl start      start the guest compositor (minis-display run) as an app-owned job
  minis-display-ctl stop       stop it
  minis-display-ctl open       bring up the desktop screen
  minis-display-ctl logs       last output of the guest compositor
  minis-display-ctl stats      frame counters per screen (run twice to see what changes)
  minis-display-ctl buffers    list the desktop's host buffers and save a small picture of each
                               in /run/minis/display/buffers

Normally used through minis-display in the guest.
"""
    }
}
