package com.openminis.app.display

import android.os.Handler
import android.os.Looper
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent

/**
 * Turns Android input on the display surface into Wayland input for the
 * host: touch (direct or trackpad), mouse, captured mouse (relative, for
 * games), stylus (tablet-v2) and keys.
 *
 * Coordinates stay in window pixels; the native side scales them to the
 * guest's logical size.
 */
class DisplayInputController(
    var touchMode: TouchMode,
    private val onPointerCaptureChanged: (Boolean) -> Unit = {},
) {
    private val handler = Handler(Looper.getMainLooper())
    private var lastButtons = 0

    private val trackpad = TrackpadGestures(object : TrackpadGestures.Output {
        override fun move(dx: Float, dy: Float) = WaylandHost.pointerRelative(dx, dy)
        override fun button(button: Int, pressed: Boolean) = WaylandHost.pointerButton(button, pressed)
        override fun scroll(axis: Int, value: Float, discrete120: Int) = WaylandHost.pointerAxis(axis, value, discrete120)
        override fun frame() = WaylandHost.pointerFrame()
    })

    private val longPressCheck = Runnable { trackpad.tick(DisplaySurfaceView.now()); scheduleLongPress() }

    private fun scheduleLongPress() {
        handler.removeCallbacks(longPressCheck)
        val at = trackpad.longPressDeadline
        if (at >= 0) handler.postAtTime(longPressCheck, at)
    }

    // ------------------------------------------------------------- touch

    fun onTouchEvent(e: MotionEvent): Boolean {
        val tool = e.getToolType(e.actionIndex)
        if (tool == MotionEvent.TOOL_TYPE_STYLUS || tool == MotionEvent.TOOL_TYPE_ERASER) return onStylus(e)
        if (tool == MotionEvent.TOOL_TYPE_MOUSE) return onMouse(e)
        return if (touchMode == TouchMode.TRACKPAD) onTrackpad(e) else onDirectTouch(e)
    }

    private fun onDirectTouch(e: MotionEvent): Boolean {
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val i = e.actionIndex
                WaylandHost.touch(WaylandHost.TOUCH_DOWN, e.getPointerId(i), e.getX(i), e.getY(i))
                WaylandHost.touch(WaylandHost.TOUCH_FRAME, 0, 0f, 0f)
            }
            MotionEvent.ACTION_MOVE -> {
                for (i in 0 until e.pointerCount) {
                    WaylandHost.touch(WaylandHost.TOUCH_MOTION, e.getPointerId(i), e.getX(i), e.getY(i))
                }
                WaylandHost.touch(WaylandHost.TOUCH_FRAME, 0, 0f, 0f)
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                WaylandHost.touch(WaylandHost.TOUCH_UP, e.getPointerId(e.actionIndex), 0f, 0f)
                WaylandHost.touch(WaylandHost.TOUCH_FRAME, 0, 0f, 0f)
            }
            MotionEvent.ACTION_CANCEL -> WaylandHost.touch(WaylandHost.TOUCH_CANCEL, 0, 0f, 0f)
        }
        return true
    }

    private fun onTrackpad(e: MotionEvent): Boolean {
        val now = e.eventTime
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val i = e.actionIndex
                trackpad.down(e.getPointerId(i), e.getX(i), e.getY(i), now)
            }
            MotionEvent.ACTION_MOVE -> for (i in 0 until e.pointerCount) trackpad.move(e.getPointerId(i), e.getX(i), e.getY(i), now)
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> trackpad.up(e.getPointerId(e.actionIndex), now)
            MotionEvent.ACTION_CANCEL -> trackpad.cancel()
        }
        scheduleLongPress()
        return true
    }

    // ------------------------------------------------------------- mouse

    private fun onMouse(e: MotionEvent): Boolean {
        when (e.actionMasked) {
            MotionEvent.ACTION_HOVER_MOVE, MotionEvent.ACTION_MOVE, MotionEvent.ACTION_DOWN, MotionEvent.ACTION_UP -> {
                WaylandHost.pointerMotion(e.x, e.y)
                syncButtons(e.buttonState)
                WaylandHost.pointerFrame()
            }
            MotionEvent.ACTION_BUTTON_PRESS, MotionEvent.ACTION_BUTTON_RELEASE -> {
                syncButtons(e.buttonState)
                WaylandHost.pointerFrame()
            }
            MotionEvent.ACTION_HOVER_EXIT -> WaylandHost.pointerLeave()
            MotionEvent.ACTION_SCROLL -> scroll(e)
        }
        return true
    }

    private fun scroll(e: MotionEvent) {
        val v = e.getAxisValue(MotionEvent.AXIS_VSCROLL)
        val h = e.getAxisValue(MotionEvent.AXIS_HSCROLL)
        // Android: positive VSCROLL = wheel away from the user = scroll up;
        // Wayland: positive = down
        if (v != 0f) WaylandHost.pointerAxis(WaylandHost.AXIS_VERTICAL, -v * 15f, (-v * 120).toInt())
        if (h != 0f) WaylandHost.pointerAxis(WaylandHost.AXIS_HORIZONTAL, h * 15f, (h * 120).toInt())
        WaylandHost.pointerFrame()
    }

    private fun syncButtons(state: Int) {
        val changed = state xor lastButtons
        if (changed == 0) return
        for ((bit, code) in BUTTONS) {
            if (changed and bit != 0) WaylandHost.pointerButton(code, state and bit != 0)
        }
        lastButtons = state
    }

    fun onGenericMotionEvent(e: MotionEvent): Boolean {
        val tool = e.getToolType(0)
        if (tool == MotionEvent.TOOL_TYPE_STYLUS || tool == MotionEvent.TOOL_TYPE_ERASER) return onStylus(e)
        if (e.isFromSource(InputDevice.SOURCE_MOUSE) || e.isFromSource(InputDevice.SOURCE_TOUCHPAD)) return onMouse(e)
        return false
    }

    /** Pointer capture (zwp_locked_pointer_v1): relative motion only. */
    fun onCapturedPointerEvent(e: MotionEvent): Boolean {
        when (e.actionMasked) {
            MotionEvent.ACTION_MOVE, MotionEvent.ACTION_HOVER_MOVE -> {
                // for SOURCE_MOUSE_RELATIVE getX/getY are the deltas
                val dx = e.x
                val dy = e.y
                if (dx != 0f || dy != 0f) WaylandHost.pointerRelative(dx, dy)
                syncButtons(e.buttonState)
                WaylandHost.pointerFrame()
            }
            MotionEvent.ACTION_BUTTON_PRESS, MotionEvent.ACTION_BUTTON_RELEASE, MotionEvent.ACTION_DOWN, MotionEvent.ACTION_UP -> {
                syncButtons(e.buttonState)
                WaylandHost.pointerFrame()
            }
            MotionEvent.ACTION_SCROLL -> scroll(e)
        }
        return true
    }

    fun onPointerCaptureChange(hasCapture: Boolean) {
        WaylandHost.pointerLockActive(hasCapture)
        onPointerCaptureChanged(hasCapture)
    }

    // ------------------------------------------------------------ stylus

    private fun onStylus(e: MotionEvent): Boolean {
        val tool = if (e.getToolType(0) == MotionEvent.TOOL_TYPE_ERASER) 1 else 0
        val action = when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> 1
            MotionEvent.ACTION_UP -> 2
            MotionEvent.ACTION_HOVER_EXIT, MotionEvent.ACTION_CANCEL -> 3
            else -> 0
        }
        // Android: tilt is the angle from vertical, orientation its direction
        val tilt = Math.toDegrees(e.getAxisValue(MotionEvent.AXIS_TILT).toDouble())
        val orient = e.orientation.toDouble()
        val tiltX = (tilt * Math.sin(orient)).toFloat()
        val tiltY = (-tilt * Math.cos(orient)).toFloat()
        WaylandHost.tablet(tool, action, e.x, e.y, e.pressure, tiltX, tiltY, e.buttonState)
        return true
    }

    // -------------------------------------------------------------- keys

    /** Returns true if the key went to the guest. */
    fun onKeyEvent(e: KeyEvent): Boolean {
        if (e.keyCode == KeyEvent.KEYCODE_BACK || e.keyCode == KeyEvent.KEYCODE_VOLUME_UP ||
            e.keyCode == KeyEvent.KEYCODE_VOLUME_DOWN || e.keyCode == KeyEvent.KEYCODE_POWER
        ) return false
        if (e.action == KeyEvent.ACTION_MULTIPLE) {
            e.characters?.let { typeText(it) }
            return true
        }
        val code = KeyMapper.evdevFor(e)
        if (code == 0) {
            // a soft keyboard key without a mapping: type its character
            val ch = e.unicodeChar
            if (e.action == KeyEvent.ACTION_DOWN && ch > 0) typeText(String(Character.toChars(ch)))
            return ch > 0
        }
        if (e.repeatCount > 0) return true // the guest does its own key repeat
        WaylandHost.key(code, e.action == KeyEvent.ACTION_DOWN)
        return true
    }

    fun tapKey(evdev: Int, shift: Boolean = false) {
        if (shift) WaylandHost.key(KeyMapper.EV_LEFTSHIFT, true)
        WaylandHost.key(evdev, true)
        WaylandHost.key(evdev, false)
        if (shift) WaylandHost.key(KeyMapper.EV_LEFTSHIFT, false)
    }

    fun typeText(text: String) {
        val (strokes, _) = KeyMapper.textToKeys(text)
        for (s in strokes) tapKey(s.evdev, s.shift)
    }

    fun release() {
        handler.removeCallbacks(longPressCheck)
        trackpad.cancel()
    }

    companion object {
        private val BUTTONS = listOf(
            MotionEvent.BUTTON_PRIMARY to WaylandHost.BTN_LEFT,
            MotionEvent.BUTTON_SECONDARY to WaylandHost.BTN_RIGHT,
            MotionEvent.BUTTON_TERTIARY to WaylandHost.BTN_MIDDLE,
            MotionEvent.BUTTON_BACK to WaylandHost.BTN_SIDE,
            MotionEvent.BUTTON_FORWARD to WaylandHost.BTN_EXTRA,
        )
    }
}
