// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.hostbridge

import org.json.JSONArray
import org.json.JSONObject

/**
 * Format of `/run/minis-host-status.json`, separated from the Android reads
 * in [HostStatusPublisher] so it is unit tested. Keys are stable: guest
 * scripts `jq` them.
 */
object HostStatusFormat {

    const val STATUS_FILE = "minis-host-status.json"
    const val PROC_FILE = "minis-proc.json"
    const val EVENTS_FILE = "android-events.jsonl"

    data class Battery(val percent: Int?, val charging: Boolean?, val plugged: String?, val temperatureTenths: Int?)

    data class Status(
        val timestampMs: Long,
        val appForeground: Boolean,
        val offloadHandlers: List<String>,
        val offloadListening: Boolean,
        val battery: Battery?,
        val storageFreeBytes: Long?,
        val storageTotalBytes: Long?,
        val storageError: String?,
        val httpProxy: String?,
        val firewallPolicy: String,
        val firewallProxyRunning: Boolean,
        val doze: JSONObject?,
        val proc: JSONObject?,
        val hooks: Int,
    )

    /** Battery "plugged" extra (BatteryManager.BATTERY_PLUGGED_*) to a word; null when on battery. */
    fun pluggedName(plugged: Int): String? = when (plugged) {
        0 -> null
        1 -> "ac"
        2 -> "usb"
        4 -> "wireless"
        8 -> "dock"
        else -> "other($plugged)"
    }

    /** level/scale to percent, null when the level is unknown. */
    fun percent(level: Int, scale: Int): Int? = if (level < 0) null else (level * 100) / scale.coerceAtLeast(1)

    fun toJson(s: Status): JSONObject {
        val json = JSONObject()
            .put("timestamp_ms", s.timestampMs)
            .put("app_foreground", s.appForeground)
            .put("offload_handlers", JSONArray(s.offloadHandlers.sorted()))
            .put("offload_listening", s.offloadListening)
        s.battery?.let { b ->
            json.put("battery_percent", b.percent ?: JSONObject.NULL)
            json.put("charging", b.charging ?: JSONObject.NULL)
            json.put("plugged", b.plugged ?: JSONObject.NULL)
            b.temperatureTenths?.let { t ->
                val c = t / 10.0
                if (c in -20.0..80.0) json.put("temperature_celsius", c) else json.put("temperature_celsius_raw", t)
            }
        }
        if (s.storageError != null) {
            json.put("storage_error", s.storageError)
        } else {
            json.put("storage_free_bytes", s.storageFreeBytes ?: JSONObject.NULL)
            json.put("storage_total_bytes", s.storageTotalBytes ?: JSONObject.NULL)
        }
        json.put("event_log", "/run/$EVENTS_FILE")
        json.put("netlog", "/run/${SandboxHttpProxy.NETLOG_NAME}")
        json.put("proc_file", "/run/$PROC_FILE")
        json.put("http_proxy", s.httpProxy ?: JSONObject.NULL)
        json.put(
            "firewall",
            JSONObject().put("policy", s.firewallPolicy).put("proxy_running", s.firewallProxyRunning),
        )
        json.put("doze", s.doze ?: JSONObject.NULL)
        json.put("event_hooks", s.hooks)
        s.proc?.let { p ->
            json.put(
                "proc",
                JSONObject()
                    .put("self_pid", p.opt("self_pid"))
                    .put("self_uid", p.opt("self_uid"))
                    .put("readable_count", p.opt("readable_count"))
                    .put("hidepid", p.opt("hidepid")),
            )
        }
        return json
    }
}
