package com.openminis.app.sandbox.hostbridge

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** `minis-on-event` bookkeeping: register, de-duplicate, limits, unregister, persistence. */
class HostEventHookTableTest {

    private fun added(c: HostEventHookTable.Change): HostEventHookTable =
        (c as? HostEventHookTable.Change.Added)?.table ?: error("expected Added, got $c")

    @Test fun `register stores the normalised command with its chat`() {
        val t = added(HostEventHookTable().register("screen_on", "hooks/on.sh  a", "chat-1"))
        assertEquals(listOf(HostEventHookTable.Hook("/var/minis/workspace/hooks/on.sh a", "chat-1")), t.forEvent("screen_on"))
        assertEquals(1, t.size)
    }

    @Test fun `the same command twice is kept once`() {
        val t = added(HostEventHookTable().register("screen_on", "/var/minis/x.sh", null))
        val again = t.register("screen_on", " /var/minis/x.sh ", "other")
        assertTrue(again is HostEventHookTable.Change.AlreadyThere)
    }

    @Test fun `unknown events and unsafe commands are refused`() {
        val unknown = HostEventHookTable().register("screen_flip", "/var/minis/x.sh", null)
        assertTrue(unknown is HostEventHookTable.Change.Refused)
        assertTrue((unknown as HostEventHookTable.Change.Refused).reason.contains("screen_on"))
        assertTrue(HostEventHookTable().register("screen_on", "/var/minis/x.sh; id", null) is HostEventHookTable.Change.Refused)
    }

    @Test fun `per-event and total limits hold`() {
        var t = HostEventHookTable()
        repeat(HostEventHookTable.MAX_PER_EVENT) { t = added(t.register("screen_on", "/var/minis/h$it.sh", null)) }
        assertTrue(t.register("screen_on", "/var/minis/more.sh", null) is HostEventHookTable.Change.Refused)
        var total = HostEventHookTable()
        var n = 0
        loop@ for (ev in HostEvents.ALL) for (i in 0 until HostEventHookTable.MAX_PER_EVENT) {
            if (total.size == HostEventHookTable.MAX_TOTAL) break@loop
            total = added(total.register(ev, "/var/minis/h${n++}.sh", null))
        }
        val last = HostEvents.ALL.last()
        assertTrue(total.register(last, "/var/minis/extra.sh", null) is HostEventHookTable.Change.Refused)
    }

    @Test fun `unregister one command or the whole event`() {
        var t = added(HostEventHookTable().register("power_connected", "/var/minis/a.sh", null))
        t = added(t.register("power_connected", "/var/minis/b.sh", null))
        val (one, n1) = t.unregister("power_connected", "/var/minis/a.sh")
        assertEquals(1, n1)
        assertEquals(listOf("/var/minis/b.sh"), one.forEvent("power_connected").map { it.command })
        val (none, n2) = t.unregister("power_connected", null)
        assertEquals(2, n2)
        assertTrue(none.hooks.isEmpty())
        val (same, n3) = t.unregister("screen_off", "/var/minis/a.sh")
        assertEquals(0, n3)
        assertEquals(t, same)
    }

    @Test fun `unregister matches the relative form it was registered with`() {
        val t = added(HostEventHookTable().register("screen_off", "x.sh", null))
        assertEquals(1, t.unregister("screen_off", "x.sh").second)
    }

    @Test fun `json round trip keeps order and owners`() {
        var t = added(HostEventHookTable().register("screen_on", "/var/minis/a.sh", "c1"))
        t = added(t.register("screen_on", "/var/minis/b.sh", null))
        t = added(t.register("battery_low", "minis-toast low", "c2"))
        val back = HostEventHookTable.fromJson(t.toJson().toString())
        assertEquals(t.forEvent("screen_on"), back.forEvent("screen_on"))
        assertEquals(t.forEvent("battery_low"), back.forEvent("battery_low"))
        assertNull(back.forEvent("screen_on")[1].owner)
    }

    @Test fun `stored entries that no longer pass are dropped, legacy strings accepted`() {
        val raw = """{"screen_on":["/var/minis/ok.sh","/bin/sh -c id",{"command":"/var/minis/x.sh; id","session":"c"}],""" +
            """"nope":["/var/minis/a.sh"],"battery_ok":[{"command":"/var/minis/b.sh","session":"c9"}]}"""
        val t = HostEventHookTable.fromJson(raw)
        assertEquals(listOf(HostEventHookTable.Hook("/var/minis/ok.sh", null)), t.forEvent("screen_on"))
        assertEquals(listOf(HostEventHookTable.Hook("/var/minis/b.sh", "c9")), t.forEvent("battery_ok"))
        assertTrue(t.forEvent("nope").isEmpty())
    }

    @Test fun `garbage or empty storage is an empty table`() {
        assertEquals(0, HostEventHookTable.fromJson(null).size)
        assertEquals(0, HostEventHookTable.fromJson("").size)
        assertEquals(0, HostEventHookTable.fromJson("[1,2]").size)
        assertEquals(0, HostEventHookTable.fromJson("{not json").size)
    }
}
