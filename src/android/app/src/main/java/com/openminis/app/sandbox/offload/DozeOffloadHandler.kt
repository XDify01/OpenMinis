// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.offload

import android.content.Context
import com.openminis.app.power.PowerOptimizationManager
import com.openminis.app.sandbox.NativeOffloadHandler
import com.openminis.app.sandbox.NativeOffloadRequest
import com.openminis.app.sandbox.NativeOffloadResult
import com.openminis.app.sandbox.hostbridge.DozeSnapshot
import org.json.JSONObject

/**
 * `minis-doze` - Doze / battery-optimisation state, and the system pages
 * where the user can exempt Minis. Everything here is unprivileged: the
 * exemption itself is always the user's tap in the system dialog.
 */
class DozeOffloadHandler(private val context: Context) : NativeOffloadHandler {
    override fun handle(request: NativeOffloadRequest): NativeOffloadResult {
        val args = OffloadArgs(request.argv.drop(1))
        if (args.hasFlag("h", "help")) return NativeOffloadResult(0, HELP)
        return try {
            when (val sub = args.positional.firstOrNull() ?: "status") {
                "status" -> ok(DozeSnapshot.json(context), args)
                "request" -> {
                    val launched = PowerOptimizationManager.requestBatteryOptimizationExemptionFromContext(context)
                    ok(DozeSnapshot.json(context).put("launched", launched).put("hint", HINT), args)
                }
                "oem" -> {
                    val launched = PowerOptimizationManager.openOemAutostartSettingsFromContext(context)
                    ok(DozeSnapshot.json(context).put("launched", launched).put("hint", HINT), args)
                }
                else -> NativeOffloadResult(2, "minis-doze: unknown subcommand '$sub'\n$HELP")
            }
        } catch (e: Throwable) {
            val body = JSONObject().put("error", "internal").put("message", e.message ?: "unknown").toString()
            NativeOffloadResult(1, OffloadOutput.formatBody(body, args) + "\n")
        }
    }

    private fun ok(json: JSONObject, args: OffloadArgs) =
        NativeOffloadResult(0, OffloadOutput.formatBody(json.toString(2), args) + "\n")

    companion object {
        private const val HINT = "The page opens only while Minis is on screen; the user decides there. Check again with minis-doze status."
        private const val HELP = """minis-doze — battery optimisation / Doze state

Usage:
  minis-doze [status]    JSON: ignoring_battery_optimizations, device_idle (Doze),
                         power_save, interactive (screen on), standby_bucket,
                         vendor, oem_autostart_guidance
  minis-doze request     Open the system dialog that exempts Minis from
                         battery optimisation (the user confirms)
  minis-doze oem         Open the vendor's autostart / background page
                         (Xiaomi, Huawei, OPPO, vivo, Samsung), when known

Notes:
  - No root needed; nothing is changed without the user's tap.
  - Background work (minis-on-event hooks, long shell commands) survives
    much better with ignoring_battery_optimizations = true.
"""
    }
}
