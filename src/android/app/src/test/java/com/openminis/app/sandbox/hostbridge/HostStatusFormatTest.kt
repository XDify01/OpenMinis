package com.openminis.app.sandbox.hostbridge

import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** The /run/minis-host-status.json keys guest scripts read. */
class HostStatusFormatTest {

    private fun status(
        battery: HostStatusFormat.Battery? = HostStatusFormat.Battery(80, true, "usb", 312),
        storageError: String? = null,
    ) = HostStatusFormat.Status(
        timestampMs = 7L,
        appForeground = false,
        offloadHandlers = listOf("minis-ps", "android-device"),
        offloadListening = true,
        battery = battery,
        storageFreeBytes = 10L,
        storageTotalBytes = 20L,
        storageError = storageError,
        httpProxy = "http://127.0.0.1:17890",
        firewallPolicy = "log",
        firewallProxyRunning = true,
        doze = JSONObject().put("device_idle", false),
        proc = JSONObject().put("self_pid", 1).put("self_uid", 2).put("readable_count", 3).put("hidepid", "h").put("processes", "big"),
        hooks = 4,
    )

    @Test fun `full status`() {
        val j = HostStatusFormat.toJson(status())
        assertEquals(7L, j.getLong("timestamp_ms"))
        assertEquals(listOf("android-device", "minis-ps"), (0 until 2).map { j.getJSONArray("offload_handlers").getString(it) })
        assertEquals(80, j.getInt("battery_percent"))
        assertTrue(j.getBoolean("charging"))
        assertEquals("usb", j.getString("plugged"))
        assertEquals(31.2, j.getDouble("temperature_celsius"), 1e-9)
        assertEquals(10L, j.getLong("storage_free_bytes"))
        assertEquals("/run/android-events.jsonl", j.getString("event_log"))
        assertEquals("/run/minis-netlog.jsonl", j.getString("netlog"))
        assertEquals("/run/minis-proc.json", j.getString("proc_file"))
        assertEquals("log", j.getJSONObject("firewall").getString("policy"))
        assertEquals(4, j.getInt("event_hooks"))
        assertFalse("the proc summary leaves the process list to minis-proc.json", j.getJSONObject("proc").has("processes"))
        assertEquals(3, j.getJSONObject("proc").getInt("readable_count"))
    }

    @Test fun `implausible temperature is reported raw, missing values as null`() {
        val j = HostStatusFormat.toJson(status(battery = HostStatusFormat.Battery(null, null, null, 2000)))
        assertTrue(j.isNull("battery_percent"))
        assertTrue(j.isNull("charging"))
        assertTrue(j.isNull("plugged"))
        assertFalse(j.has("temperature_celsius"))
        assertEquals(2000, j.getInt("temperature_celsius_raw"))
    }

    @Test fun `storage error replaces the numbers`() {
        val j = HostStatusFormat.toJson(status(storageError = "boom"))
        assertEquals("boom", j.getString("storage_error"))
        assertFalse(j.has("storage_free_bytes"))
    }

    @Test fun `battery helpers`() {
        assertEquals(50, HostStatusFormat.percent(50, 100))
        assertEquals(50, HostStatusFormat.percent(1, 2))
        assertNull(HostStatusFormat.percent(-1, 100))
        assertEquals("a zero scale counts as 1", 500, HostStatusFormat.percent(5, 0))
        assertNull(HostStatusFormat.pluggedName(0))
        assertEquals("ac", HostStatusFormat.pluggedName(1))
        assertEquals("wireless", HostStatusFormat.pluggedName(4))
        assertEquals("other(16)", HostStatusFormat.pluggedName(16))
    }
}
