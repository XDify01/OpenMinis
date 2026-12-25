package com.openminis.app.sandbox.hostbridge

import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

/** Event detection and the /run/android-events.jsonl format. */
class HostEventsTest {

    @Test fun `battery hysteresis fires once each way`() {
        var low = false
        val fired = mutableListOf<String>()
        for (pct in listOf(30, 16, 15, 14, 16, 19, 15, 19, 20, 25, 15)) {
            val (next, ev) = HostEvents.batteryStep(low, pct)
            low = next
            ev?.let { fired += "$it@$pct" }
        }
        assertEquals(listOf("battery_low@15", "battery_ok@20", "battery_low@15"), fired)
    }

    @Test fun `edge fires only on a change after the first reading`() {
        assertNull(HostEvents.edge(null, true, "on", "off"))
        assertNull(HostEvents.edge(true, true, "on", "off"))
        assertEquals("off", HostEvents.edge(true, false, "on", "off"))
        assertEquals("on", HostEvents.edge(false, true, "on", "off"))
    }

    @Test fun `event line has ts, type and extras, which cannot override them`() {
        val o = JSONObject(HostEvents.eventLine(1234L, "battery_low", mapOf("percent" to 15, "type" to "x", "none" to null)))
        assertEquals(1234L, o.getLong("ts"))
        assertEquals("battery_low", o.getString("type"))
        assertEquals(15, o.getInt("percent"))
        assertEquals(JSONObject.NULL, o.get("none"))
        assertEquals(false, HostEvents.eventLine(1, "screen_on").contains("\n"))
    }

    @Test fun `log is trimmed to the last lines only when too big`() {
        assertNull(HostEvents.trimLog(10, { error("not read") }, maxBytes = 100))
        val lines = (1..10).map { "l$it" } + ""
        assertEquals("l8\nl9\nl10\n", HostEvents.trimLog(1000, { lines }, maxBytes = 100, keepLines = 3))
        assertEquals("", HostEvents.trimLog(1000, { listOf("", " ") }, maxBytes = 100))
    }

    @Test fun `every event name is well formed and unique`() {
        assertEquals(HostEvents.ALL.size, HostEvents.ALL.toSet().size)
        HostEvents.ALL.forEach { assert(GuestHookCommand.isEventName(it)) { it } }
    }
}
