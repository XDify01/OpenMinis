package com.openminis.app.sandbox.offload

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** Argument shapes of minis-toast, minis-notify and minis-on-event. */
class HostBridgeArgsTest {

    @Test fun `double dash splits options from the hook command line`() {
        val (opts, rest) = HostBridgeArgs.splitAtDoubleDash(listOf("register", "screen_on", "--", "x.sh", "--", "-v"))
        assertEquals(listOf("register", "screen_on"), opts)
        assertEquals(listOf("x.sh", "--", "-v"), rest)
        val (all, none) = HostBridgeArgs.splitAtDoubleDash(listOf("list"))
        assertEquals(listOf("list"), all)
        assertNull(none)
    }

    @Test fun `hook command sources in order`() {
        assertEquals("x.sh -v", HostBridgeArgs.hookCommand(listOf("register", "e", "ignored"), listOf("x.sh", "-v"), "c"))
        assertEquals("a.sh b", HostBridgeArgs.hookCommand(listOf("register", "e", "a.sh", "b"), null, "c"))
        assertEquals("c.sh", HostBridgeArgs.hookCommand(listOf("register", "e"), emptyList(), "c.sh"))
        assertNull(HostBridgeArgs.hookCommand(listOf("unregister", "e"), null, " "))
    }

    @Test fun `notify actions pair up`() {
        val ok = HostBridgeArgs.notifyActions(
            mapOf("action-label" to "Run", "action-command" to "x.sh", "action-label-3" to "Three", "action-command-3" to "y.sh")::get,
        )
        assertEquals(
            HostBridgeArgs.Either.Right(listOf(HostBridgeArgs.NotifyAction("Run", "x.sh"), HostBridgeArgs.NotifyAction("Three", "y.sh"))),
            ok,
        )
        assertEquals(HostBridgeArgs.Either.Right(emptyList<HostBridgeArgs.NotifyAction>()), HostBridgeArgs.notifyActions { null })
        val half = HostBridgeArgs.notifyActions(mapOf("action-label-2" to "x")::get)
        assertTrue(half is HostBridgeArgs.Either.Left && half.value.contains("--action-command-2"))
        val long = HostBridgeArgs.notifyActions(mapOf("action-label" to "x".repeat(31), "action-command" to "y")::get)
        assertTrue(long is HostBridgeArgs.Either.Left)
    }

    @Test fun `action option names`() {
        assertEquals("action-label" to "action-command", HostBridgeArgs.actionKeys(1))
        assertEquals("action-label-3" to "action-command-3", HostBridgeArgs.actionKeys(3))
    }

    @Test fun `toast text from words or option`() {
        assertEquals("hello world", HostBridgeArgs.toastText(listOf("hello", "world"), "x"))
        assertEquals("x", HostBridgeArgs.toastText(emptyList(), "x"))
        assertNull(HostBridgeArgs.toastText(emptyList(), " "))
    }

    @Test fun `the parser sees the boolean flags declared by the handlers`() {
        val a = OffloadArgs(listOf("--long", "hi"), setOf("long"))
        assertTrue(a.hasFlag("long"))
        assertEquals(listOf("hi"), a.positional)
        val n = OffloadArgs(listOf("--silent", "post", "--title", "T"), setOf("silent"))
        assertEquals(listOf("post"), n.positional)
        assertEquals("T", n.get("title"))
    }
}
