package com.openminis.app.display

import kotlin.math.abs
import kotlin.math.hypot

/**
 * Trackpad mode: the phone screen acts like a laptop touchpad for the guest
 * desktop, as in Termux:X11. Pure logic (no Android types) so it can be unit
 * tested; [DisplayInputController] feeds it touches and forwards the output
 * to the Wayland host.
 *
 *  - one finger moves the pointer (relative, with [sensitivity])
 *  - tap = left click, two-finger tap = right click, three-finger tap = middle
 *  - tap, then touch again and move = drag with the left button held
 *  - two fingers moving = scroll
 *  - long press without moving = right click
 */
class TrackpadGestures(
    private val out: Output,
    var sensitivity: Float = 1.6f,
    private val touchSlop: Float = 12f,
    private val tapTimeoutMs: Long = 220,
    private val doubleTapWindowMs: Long = 260,
    private val longPressMs: Long = 550,
    private val scrollStepPx: Float = 40f,
) {
    interface Output {
        fun move(dx: Float, dy: Float)
        fun button(button: Int, pressed: Boolean)
        /** axis: 0 vertical, 1 horizontal; value in logical pixels, discrete120 for wheel-like steps. */
        fun scroll(axis: Int, value: Float, discrete120: Int)
        fun frame()
    }

    private data class Finger(var x: Float, var y: Float, val downX: Float, val downY: Float)

    private val fingers = LinkedHashMap<Int, Finger>()
    private var gestureStartMs = 0L
    private var maxFingers = 0
    private var moved = false
    private var dragging = false
    private var lastTapUpMs = -1L
    private var longPressFired = false
    private var scrollAccX = 0f
    private var scrollAccY = 0f

    /** The time at which [tick] should be called to detect a long press, or -1. */
    var longPressDeadline: Long = -1L
        private set

    fun down(id: Int, x: Float, y: Float, now: Long) {
        if (fingers.isEmpty()) {
            gestureStartMs = now
            maxFingers = 0
            moved = false
            longPressFired = false
            scrollAccX = 0f
            scrollAccY = 0f
            // touched again right after a tap: start a drag
            if (lastTapUpMs >= 0 && now - lastTapUpMs <= doubleTapWindowMs) {
                dragging = true
                out.button(BTN_LEFT, true)
                out.frame()
            }
            longPressDeadline = if (dragging) -1L else now + longPressMs
        } else {
            longPressDeadline = -1L
        }
        fingers[id] = Finger(x, y, x, y)
        if (fingers.size > maxFingers) maxFingers = fingers.size
    }

    fun move(id: Int, x: Float, y: Float, now: Long) {
        val f = fingers[id] ?: return
        val dx = x - f.x
        val dy = y - f.y
        f.x = x
        f.y = y
        if (!moved && hypot(x - f.downX, y - f.downY) > touchSlop) {
            moved = true
            longPressDeadline = -1L
        }
        if (!moved) return
        when (fingers.size) {
            1 -> {
                if (id == fingers.keys.first()) {
                    out.move(dx * sensitivity, dy * sensitivity)
                    out.frame()
                }
            }
            2 -> {
                // average of both fingers: count each move once per pair
                scrollAccY += -dy / 2f
                scrollAccX += -dx / 2f
                emitScroll()
            }
        }
    }

    private fun emitScroll() {
        var sent = false
        if (abs(scrollAccY) >= scrollStepPx / 4) {
            val steps = (scrollAccY / scrollStepPx * 120).toInt()
            out.scroll(0, scrollAccY, steps)
            scrollAccY = 0f
            sent = true
        }
        if (abs(scrollAccX) >= scrollStepPx / 4) {
            val steps = (scrollAccX / scrollStepPx * 120).toInt()
            out.scroll(1, scrollAccX, steps)
            scrollAccX = 0f
            sent = true
        }
        if (sent) out.frame()
    }

    fun up(id: Int, now: Long) {
        fingers.remove(id) ?: return
        if (fingers.isNotEmpty()) return
        longPressDeadline = -1L
        if (dragging) {
            out.button(BTN_LEFT, false)
            out.frame()
            dragging = false
            lastTapUpMs = -1L
            return
        }
        if (longPressFired) {
            lastTapUpMs = -1L
            return
        }
        val quick = now - gestureStartMs <= tapTimeoutMs
        if (!moved && quick) {
            val btn = when (maxFingers) {
                1 -> BTN_LEFT
                2 -> BTN_RIGHT
                else -> BTN_MIDDLE
            }
            click(btn)
            lastTapUpMs = if (maxFingers == 1) now else -1L
        } else {
            lastTapUpMs = -1L
        }
    }

    fun cancel() {
        if (dragging) {
            out.button(BTN_LEFT, false)
            out.frame()
        }
        fingers.clear()
        dragging = false
        longPressDeadline = -1L
        lastTapUpMs = -1L
    }

    /** Call at [longPressDeadline]. */
    fun tick(now: Long) {
        if (longPressDeadline < 0 || now < longPressDeadline) return
        longPressDeadline = -1L
        if (fingers.size == 1 && !moved && !dragging) {
            longPressFired = true
            click(BTN_RIGHT)
        }
    }

    private fun click(btn: Int) {
        out.button(btn, true)
        out.frame()
        out.button(btn, false)
        out.frame()
    }

    companion object {
        const val BTN_LEFT = 0x110
        const val BTN_RIGHT = 0x111
        const val BTN_MIDDLE = 0x112
    }
}
