// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.offload

import com.openminis.app.sandbox.ExecutionCoordinator
import com.openminis.app.sandbox.NativeOffloadHandler
import com.openminis.app.sandbox.NativeOffloadRequest
import com.openminis.app.sandbox.NativeOffloadResult
import com.openminis.app.sandbox.hostbridge.HostEventHookTable
import com.openminis.app.sandbox.hostbridge.HostEventHooks
import com.openminis.app.sandbox.hostbridge.HostEvents
import com.openminis.app.sandbox.hostbridge.HostStatusFormat
import org.json.JSONArray
import org.json.JSONObject

/**
 * `minis-on-event` - run a guest command when an Android event happens
 * (screen on/off, charger, battery low/ok, Doze, network). Registrations
 * persist; events also go to /run/android-events.jsonl whether or not a
 * hook is registered.
 */
class HostEventOffloadHandler : NativeOffloadHandler {
    override fun handle(request: NativeOffloadRequest): NativeOffloadResult {
        val (optionPart, afterDashes) = HostBridgeArgs.splitAtDoubleDash(request.argv.drop(1))
        val args = OffloadArgs(optionPart)
        if (args.hasFlag("h", "help")) return NativeOffloadResult(0, HELP)
        return when (val sub = args.positional.firstOrNull() ?: "list") {
            "list" -> ok(listJson(), args)
            "events" -> ok(JSONObject().put("events", JSONArray(HostEvents.ALL)), args)
            "register", "add" -> {
                val event = args.positional.getOrNull(1)
                    ?: return error("missing <event>", args, withHelp = true)
                val cmd = HostBridgeArgs.hookCommand(args.positional, afterDashes, args.get("command"))
                    ?: return error("missing <command>", args, withHelp = true)
                val owner = request.sessionId?.let { ExecutionCoordinator.mountedSessionIdFor(it) }
                when (val change = HostEventHooks.register(event, cmd, owner)) {
                    is HostEventHookTable.Change.Added -> ok(
                        JSONObject().put("ok", true).put("event", event.trim())
                            .put("command", change.hook.command).put("added", true),
                        args,
                    )
                    is HostEventHookTable.Change.AlreadyThere -> ok(
                        JSONObject().put("ok", true).put("event", event.trim())
                            .put("command", change.hook.command).put("added", false),
                        args,
                    )
                    is HostEventHookTable.Change.Refused -> error(change.reason, args)
                }
            }
            "unregister", "remove", "rm" -> {
                val event = args.positional.getOrNull(1)
                    ?: return error("missing <event>", args, withHelp = true)
                val cmd = HostBridgeArgs.hookCommand(args.positional, afterDashes, args.get("command"))
                val removed = HostEventHooks.unregister(event, cmd)
                ok(JSONObject().put("ok", true).put("event", event).put("removed", removed), args)
            }
            else -> error("unknown subcommand '$sub'", args, withHelp = true)
        }
    }

    private fun listJson(): JSONObject = JSONObject()
        .put("hooks", HostEventHooks.table().toJson())
        .put("events", JSONArray(HostEvents.ALL))
        .put("event_log", "/run/${HostStatusFormat.EVENTS_FILE}")

    private fun ok(json: JSONObject, args: OffloadArgs) =
        NativeOffloadResult(0, OffloadOutput.formatBody(json.toString(2), args) + "\n")

    private fun error(message: String, args: OffloadArgs, withHelp: Boolean = false): NativeOffloadResult {
        val body = JSONObject().put("error", "invalid_args").put("message", "minis-on-event: $message").toString()
        return NativeOffloadResult(2, OffloadOutput.formatBody(body, args) + "\n" + if (withHelp) HELP else "")
    }

    companion object {
        private const val HELP = """minis-on-event — run a guest command when an Android event happens

Usage:
  minis-on-event [list]                      Registered hooks (JSON)
  minis-on-event events                      Event names
  minis-on-event register <event> <command...>
  minis-on-event register <event> -- <command with -options...>
  minis-on-event unregister <event> [<command...>]   All of the event's hooks without a command

Events:
  screen_on screen_off power_connected power_disconnected
  battery_low (<= 15%) battery_ok (>= 20% again)
  doze_enter doze_exit network_available network_lost

Commands:
  One program plus plain words: a path under /var/minis/ (relative = this
  chat's workspace; /var/minis/shared/ is the same for every chat) or a
  minis-* / android-* CLI by name. No shell syntax, quotes, pipes,
  redirection or variables - put logic in a script. The hook runs in its
  own shell with the registering chat's /var/minis, gets MINIS_EVENT=<event>
  and MINIS_HOOK=on-event, may run 2 minutes, and its output is not shown.
  Hooks persist across restarts and fire while Minis is running.

Files:
  /run/android-events.jsonl    every event, one JSON object per line
  /run/minis-host-status.json  current host state (refreshed on each event)

Examples:
  minis-on-event register power_connected /var/minis/shared/hooks/sync.sh
  minis-on-event register battery_low -- minis-notify --title Battery --body low
  minis-on-event unregister power_connected
"""
    }
}
