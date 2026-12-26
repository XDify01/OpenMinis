package com.openminis.app.display

import android.view.KeyEvent
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/** Pure logic of the Linux desktop screen: settings, session file, keys, trackpad. */
class DisplayLogicTest {

    @Test
    fun `guest scale follows three quarters of the density in quarter steps`() {
        assertEquals(270, DisplaySettings.autoGuestScale120(480)) // 3.0x -> 2.25
        assertEquals(240, DisplaySettings.autoGuestScale120(420)) // 2.625x -> 2.0
        assertEquals(120, DisplaySettings.autoGuestScale120(160)) // never below 1x
        assertEquals(360, DisplaySettings.autoGuestScale120(1000)) // never above 3x
        // rendering at half size halves the scale
        assertEquals(150, DisplaySettings.autoGuestScale120(480, 50))
    }

    @Test
    fun `an explicit guest scale wins and is clamped`() {
        assertEquals(180, DisplaySettings(guestScale120 = 180).effectiveGuestScale120(480))
        assertEquals(120, DisplaySettings(guestScale120 = 60).effectiveGuestScale120(480))
        assertEquals(480, DisplaySettings(guestScale120 = 999).effectiveGuestScale120(480))
    }

    @Test
    fun `render divisor is 120 times the inverse of the render scale`() {
        assertEquals(120, DisplaySettings.renderDivisor120(100))
        assertEquals(160, DisplaySettings.renderDivisor120(75))
        assertEquals(240, DisplaySettings.renderDivisor120(50))
        assertEquals(480, DisplaySettings.renderDivisor120(1)) // clamped to 25 %
    }

    @Test
    fun `native flags follow the settings`() {
        val all = DisplaySettings(cpuSwizzle = true).nativeFlags()
        assertEquals(
            WaylandHost.FLAG_DMABUF or WaylandHost.FLAG_ZERO_COPY or WaylandHost.FLAG_DMABUF_COPY_FALLBACK or
                WaylandHost.FLAG_CPU_SWIZZLE or WaylandHost.FLAG_LINEAR_ONLY,
            all,
        )
        // zero copy needs dmabuf
        val noDmabuf = DisplaySettings(dmabuf = false).nativeFlags()
        assertEquals(0, noDmabuf and (WaylandHost.FLAG_DMABUF or WaylandHost.FLAG_ZERO_COPY))
    }

    @Test
    fun `scale is written as a plain decimal`() {
        assertEquals("1", DisplaySessionEnv.formatScale(120))
        assertEquals("2", DisplaySessionEnv.formatScale(240))
        assertEquals("2.25", DisplaySessionEnv.formatScale(270))
        assertEquals("1.5", DisplaySessionEnv.formatScale(180))
        assertEquals("1.75", DisplaySessionEnv.formatScale(210))
    }

    @Test
    fun `session env holds only keys and values the guest script accepts`() {
        val env = DisplaySessionEnv.render(
            DisplaySettings(compositor = GuestCompositor.SWAY, clientZeroCopy = true, debugLog = true),
            guestScale120 = 270,
            outputs = 5,
        )
        val values = env.lines().filter { it.isNotBlank() && !it.startsWith("#") }.associate {
            val (k, v) = it.split("=", limit = 2)
            k to v
        }
        assertEquals("sway", values["MINIS_DISPLAY_COMPOSITOR"])
        assertEquals("2.25", values["MINIS_DISPLAY_SCALE"])
        assertEquals("2", values["MINIS_DISPLAY_OUTPUTS"]) // at most two outputs
        assertEquals("1", values["MINIS_DISPLAY_CLIENT_ZERO_COPY"])
        assertEquals("1", values["MINIS_DISPLAY_DEBUG"])

        // The guest script reads the file with an allowlist of keys and of
        // value characters; every line we write must pass it.
        val script = guestScript().readText()
        for ((k, v) in values) {
            assertTrue("minis-display does not read $k", script.contains(k))
            assertTrue("value '$v' of $k has characters the script drops", v.matches(Regex("[A-Za-z0-9._-]+")))
        }
    }

    @Test
    fun `guest script offers the commands the app and the docs use`() {
        val script = guestScript().readText()
        for (cmd in listOf("setup", "run", "env", "test", "keymap", "build-gpu")) {
            assertTrue("minis-display lacks '$cmd'", script.contains("    $cmd)"))
        }
        // The app starts the session with exactly this command.
        assertTrue(script.startsWith("#!/bin/bash"))
    }

    @Test
    fun `physical keyboard scan codes pass through, soft keys are mapped`() {
        assertEquals(30, KeyMapper.evdevFor(KeyEvent.KEYCODE_A, 30))
        assertEquals(30, KeyMapper.evdevFor(KeyEvent.KEYCODE_A, 0))
        assertEquals(28, KeyMapper.evdevFor(KeyEvent.KEYCODE_ENTER, 0))
        assertEquals(14, KeyMapper.evdevFor(KeyEvent.KEYCODE_DEL, 0))
        assertEquals(1, KeyMapper.evdevFor(KeyEvent.KEYCODE_ESCAPE, 0))
        assertEquals(0, KeyMapper.evdevFor(KeyEvent.KEYCODE_UNKNOWN, 0))
    }

    @Test
    fun `ascii text becomes US key strokes and the rest is counted`() {
        val (strokes, skipped) = KeyMapper.textToKeys("Hi!é")
        assertEquals(1, skipped)
        assertEquals(
            listOf(KeyMapper.Stroke(35, true), KeyMapper.Stroke(23, false), KeyMapper.Stroke(2, true)),
            strokes,
        )
    }

    private class Recorder : TrackpadGestures.Output {
        val events = ArrayList<String>()
        override fun move(dx: Float, dy: Float) { events += "move ${dx.toInt()},${dy.toInt()}" }
        override fun button(button: Int, pressed: Boolean) { events += "button ${button.toString(16)} $pressed" }
        override fun scroll(axis: Int, value: Float, discrete120: Int) { events += "scroll $axis $discrete120" }
        override fun frame() {}
    }

    @Test
    fun `trackpad tap clicks, two finger tap right clicks`() {
        val r = Recorder()
        val t = TrackpadGestures(r)
        t.down(0, 100f, 100f, 0)
        t.up(0, 100)
        assertEquals(listOf("button 110 true", "button 110 false"), r.events)
        r.events.clear()
        t.down(0, 100f, 100f, 1000)
        t.down(1, 200f, 100f, 1010)
        t.up(1, 1080)
        t.up(0, 1090)
        assertEquals(listOf("button 111 true", "button 111 false"), r.events)
    }

    @Test
    fun `trackpad moves relative and scrolls with two fingers`() {
        val r = Recorder()
        val t = TrackpadGestures(r, sensitivity = 2f)
        t.down(0, 0f, 0f, 0)
        t.move(0, 20f, 0f, 10) // past the slop
        t.move(0, 30f, 5f, 20)
        t.up(0, 400)
        assertEquals(listOf("move 40,0", "move 20,10"), r.events)
        r.events.clear()
        t.down(0, 0f, 0f, 1000)
        t.down(1, 100f, 0f, 1000)
        t.move(0, 0f, 40f, 1010)
        t.move(1, 100f, 40f, 1010)
        assertTrue(r.events.any { it.startsWith("scroll 0 ") })
        t.up(0, 1100)
        t.up(1, 1100)
    }

    @Test
    fun `tap then touch again drags with the left button`() {
        val r = Recorder()
        val t = TrackpadGestures(r)
        t.down(0, 0f, 0f, 0)
        t.up(0, 50)
        r.events.clear()
        t.down(0, 0f, 0f, 150) // within the double tap window
        t.move(0, 50f, 0f, 200)
        t.up(0, 600)
        assertEquals("button 110 true", r.events.first())
        assertEquals("button 110 false", r.events.last())
    }

    @Test
    fun `long press right clicks`() {
        val r = Recorder()
        val t = TrackpadGestures(r)
        t.down(0, 0f, 0f, 0)
        t.tick(t.longPressDeadline)
        t.up(0, 900)
        assertEquals(listOf("button 111 true", "button 111 false"), r.events)
    }

    private fun guestScript(): File {
        val candidates = listOf(
            File("src/main/assets/default_mount/usr/local/bin/minis-display"),
            File("app/src/main/assets/default_mount/usr/local/bin/minis-display"),
        )
        return candidates.first { it.isFile }
    }

    @Test
    fun `a failed start names the script's last message`() {
        val out = """
            minis-display: first start: running setup
            minis-display: the host socket /run/minis/display/wayland-host is missing: start the desktop from the app
        """.trimIndent()
        assertEquals(
            "the guest compositor exited with code 1: the host socket /run/minis/display/wayland-host is missing: " +
                "start the desktop from the app; see minis-display logs",
            DisplaySession.failureMessage(1, out),
        )
        assertEquals(
            "the guest compositor exited with code 2; see minis-display logs",
            DisplaySession.failureMessage(2, ""),
        )
        // the closing line says only the code, which the message already has
        assertEquals(
            "the guest compositor exited with code 1: the compositor did not start (exit 1); log above; see minis-display logs",
            DisplaySession.failureMessage(
                1,
                "minis-display: the compositor did not start (exit 1); log above\nminis-display: compositor exited (1)",
            ),
        )
    }

    @Test
    fun `a still long press with direct touch becomes a right click once`() {
        val p = DirectLongPress(slopPx = 24f)
        p.down(100f, 200f)
        assertTrue(p.move(110f, 210f)) // small wobble still counts
        assertEquals(100f to 200f, p.fire())
        assertTrue(p.fired)
        assertEquals(null, p.fire()) // only once per gesture
        p.end()
        assertTrue(!p.fired)
    }

    @Test
    fun `moving or a second finger cancels the long press`() {
        val p = DirectLongPress(slopPx = 24f)
        p.down(100f, 200f)
        assertTrue(!p.move(100f, 240f))
        assertEquals(null, p.fire())
        p.down(100f, 200f)
        p.cancel()
        assertEquals(null, p.fire())
        assertTrue(!p.fired)
    }
}
