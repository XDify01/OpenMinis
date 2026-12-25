// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.offload

import android.content.Context
import com.openminis.app.sandbox.NativeOffloadHandler
import com.openminis.app.sandbox.NativeOffloadRequest
import com.openminis.app.sandbox.NativeOffloadResult
import com.openminis.app.sandbox.hostbridge.FirewallPolicy
import com.openminis.app.sandbox.hostbridge.SandboxFirewall
import com.openminis.app.sandbox.hostbridge.SandboxHttpProxy
import org.json.JSONObject

/**
 * `minis-firewall` - the sandbox network policy (no root, no VpnService):
 * a loopback proxy the sandbox's proxy variables point at logs and refuses
 * requests. See [FirewallPolicy].
 */
class FirewallOffloadHandler(private val context: Context) : NativeOffloadHandler {
    override fun handle(request: NativeOffloadRequest): NativeOffloadResult {
        val args = OffloadArgs(request.argv.drop(1), setOf("strict"))
        if (args.hasFlag("h", "help")) return NativeOffloadResult(0, HELP)
        return try {
            when (val sub = args.positional.firstOrNull() ?: "status") {
                "status" -> ok(SandboxFirewall.snapshot(context), args)
                "set" -> {
                    val raw = args.positional.getOrNull(1)
                        ?: return NativeOffloadResult(2, "minis-firewall: missing policy\n$HELP")
                    val policy = FirewallPolicy.parse(raw)
                        ?: return NativeOffloadResult(2, "minis-firewall: unknown policy '$raw' (allow|log|wifi-only|deny)\n")
                    set(policy, args)
                }
                "log" -> set(FirewallPolicy.LOG, args)
                "cut" -> set(FirewallPolicy.DENY, args)
                "netlog" -> {
                    val limit = (args.getInt("limit") ?: 20).coerceIn(1, 200)
                    ok(
                        JSONObject()
                            .put("recent", SandboxHttpProxy.recentJson(limit))
                            .put("file", "/run/${SandboxHttpProxy.NETLOG_NAME}")
                            .put("proxy_running", SandboxHttpProxy.isRunning()),
                        args,
                    )
                }
                else -> NativeOffloadResult(2, "minis-firewall: unknown subcommand '$sub'\n$HELP")
            }
        } catch (e: Throwable) {
            val body = JSONObject().put("error", "internal").put("message", e.message ?: "unknown").toString()
            NativeOffloadResult(1, OffloadOutput.formatBody(body, args) + "\n")
        }
    }

    private fun set(policy: FirewallPolicy, args: OffloadArgs): NativeOffloadResult {
        val strict = args.hasFlag("strict")
        if (strict && policy != FirewallPolicy.WIFI_ONLY) {
            return NativeOffloadResult(2, "minis-firewall: --strict only goes with wifi-only\n")
        }
        val started = SandboxFirewall.setPolicy(context, policy)
        val json = SandboxFirewall.snapshot(context)
        if (strict) json.put("strict", SandboxFirewall.applyStrict(context))
        if (!started) {
            json.put("error", "proxy_unavailable")
            return NativeOffloadResult(1, OffloadOutput.formatBody(json.toString(2), args) + "\n")
        }
        return ok(json, args)
    }

    private fun ok(json: JSONObject, args: OffloadArgs) =
        NativeOffloadResult(0, OffloadOutput.formatBody(json.toString(2), args) + "\n")

    companion object {
        private const val HELP = """minis-firewall — sandbox network policy (no root, no VpnService)

Usage:
  minis-firewall [status]
  minis-firewall set allow|log|wifi-only|deny
  minis-firewall set wifi-only --strict
  minis-firewall log                 Same as set log
  minis-firewall cut                 Same as set deny
  minis-firewall netlog [--limit N]  Recent requests (method, host:port, denied)

Policies:
  allow      no proxy; the sandbox connects as before (default)
  log        every request through 127.0.0.1:17890, logged, none refused
  wifi-only  logged; refused (HTTP 403) while the active network is not Wi-Fi
  deny       logged; every request refused (HTTP 403)

Notes:
  - Works through http_proxy / https_proxy, so it covers curl, wget, pip,
    npm, git over https, pacman and the like. Programs that ignore those
    variables (raw sockets, ssh, ping) are not affected: blocking them
    would need root or a VpnService. Not a security boundary.
  - The log (/run/minis-netlog.jsonl) has method and host:port only,
    never paths, queries or headers.
  - A shell route in Settings > Network overrides the proxy variables.
  - Live shells get the new variables at once; a program already running
    keeps the ones it started with.
  - --strict binds the WHOLE app to Wi-Fi, model requests included: with
    no Wi-Fi the chat stops working until another policy is set or the
    app restarts.
"""
    }
}
