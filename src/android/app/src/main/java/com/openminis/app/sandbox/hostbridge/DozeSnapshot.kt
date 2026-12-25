// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.hostbridge

import android.content.Context
import android.os.PowerManager
import com.openminis.app.power.PowerOptimizationManager
import org.json.JSONObject

/** Doze / battery-optimisation state for `minis-doze` and the host status file. No root needed. */
object DozeSnapshot {
    fun json(context: Context): JSONObject {
        val app = context.applicationContext
        val pm = app.getSystemService(Context.POWER_SERVICE) as? PowerManager
        val json = JSONObject()
            .put("ignoring_battery_optimizations", PowerOptimizationManager.isIgnoringBatteryOptimizations(app))
            .put("device_idle", pm?.isDeviceIdleMode == true)
            .put("power_save", pm?.isPowerSaveMode == true)
            .put("interactive", pm?.isInteractive == true)
            .put("oem_autostart_guidance", PowerOptimizationManager.needsOemAutostartGuidance())
            .put("vendor", PowerOptimizationManager.Vendor.current().name)
        if (android.os.Build.VERSION.SDK_INT >= 28) {
            val usm = app.getSystemService(Context.USAGE_STATS_SERVICE) as? android.app.usage.UsageStatsManager
            usm?.let { json.put("standby_bucket", bucketName(it.appStandbyBucket)) }
        }
        return json
    }

    /** App standby bucket constants (UsageStatsManager.STANDBY_BUCKET_*) to names. */
    fun bucketName(bucket: Int): String = when (bucket) {
        5 -> "exempted"
        10 -> "active"
        20 -> "working_set"
        30 -> "frequent"
        40 -> "rare"
        45 -> "restricted"
        50 -> "never"
        else -> "unknown($bucket)"
    }
}
