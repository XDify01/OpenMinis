package com.openminis.app.display

import android.util.Log
import android.view.Surface
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * The app's own Wayland server (native, `libminis_wayland.so`), which the
 * guest's nested compositor (labwc, sway, Weston) connects to as its parent
 * display. One per process, independent of any Activity: it lives as long as
 * the display session, so rotating or backgrounding the screen keeps the
 * guest desktop running ("lid closed").
 *
 * Every call only queues a command for the native server thread, so all of
 * them are safe from the UI thread. Callbacks arrive on the server thread
 * and are published as [StateFlow]s.
 */
object WaylandHost {
    private const val TAG = "WaylandHost"

    /** Native flag bits, see jni_bridge.c. */
    const val FLAG_DMABUF = 1
    const val FLAG_ZERO_COPY = 2
    const val FLAG_DMABUF_COPY_FALLBACK = 4
    const val FLAG_CPU_SWIZZLE = 8
    const val FLAG_LINEAR_ONLY = 16

    /** wlh_log levels. */
    const val LOG_DEBUG = 0
    const val LOG_INFO = 1

    /** Touch actions for [touch]. */
    const val TOUCH_DOWN = 0
    const val TOUCH_UP = 1
    const val TOUCH_MOTION = 2
    const val TOUCH_FRAME = 3
    const val TOUCH_CANCEL = 4

    /** Linux input button codes. */
    const val BTN_LEFT = 0x110
    const val BTN_RIGHT = 0x111
    const val BTN_MIDDLE = 0x112
    const val BTN_SIDE = 0x113
    const val BTN_EXTRA = 0x114

    const val AXIS_VERTICAL = 0
    const val AXIS_HORIZONTAL = 1

    data class Toplevel(val slot: Int, val title: String, val appId: String, val mapped: Boolean)

    data class TextInputState(val enabled: Boolean, val purpose: Int, val hint: Int)

    private val libraryLoaded: Boolean = try {
        System.loadLibrary("minis_wayland")
        true
    } catch (t: Throwable) {
        Log.e(TAG, "libminis_wayland not available", t)
        false
    }

    @Volatile private var handle = 0L

    private val _running = MutableStateFlow(false)
    val running: StateFlow<Boolean> = _running.asStateFlow()

    private val _clients = MutableStateFlow(0)
    val clients: StateFlow<Int> = _clients.asStateFlow()

    private val _toplevels = MutableStateFlow<Map<Int, Toplevel>>(emptyMap())
    val toplevels: StateFlow<Map<Int, Toplevel>> = _toplevels.asStateFlow()

    private val _textInput = MutableStateFlow(TextInputState(false, 0, 0))
    val textInput: StateFlow<TextInputState> = _textInput.asStateFlow()

    private val _pointerLockRequested = MutableStateFlow(false)
    val pointerLockRequested: StateFlow<Boolean> = _pointerLockRequested.asStateFlow()

    private val _firstFrame = MutableStateFlow(false)
    val firstFrame: StateFlow<Boolean> = _firstFrame.asStateFlow()

    /** Text the guest put on its clipboard; the UI copies it to Android's. */
    @Volatile var onGuestClipboardText: ((String) -> Unit)? = null

    val isAvailable: Boolean get() = libraryLoaded

    /**
     * Start the server listening on [socketPath]. Returns false if the
     * native library is missing or the socket could not be bound.
     */
    @Synchronized
    fun start(socketPath: String, keymapPath: String?, flags: Int, logLevel: Int = LOG_INFO): Boolean {
        if (!libraryLoaded) return false
        if (handle != 0L) return true
        val h = nativeCreate(socketPath, keymapPath, flags, logLevel)
        if (h == 0L) {
            Log.e(TAG, "native server failed to start on $socketPath")
            return false
        }
        handle = h
        _firstFrame.value = false
        _running.value = true
        Log.i(TAG, "Wayland host listening on $socketPath (flags=$flags)")
        return true
    }

    @Synchronized
    fun stop() {
        val h = handle
        if (h == 0L) return
        handle = 0L
        nativeDestroy(h)
        _running.value = false
        _clients.value = 0
        _toplevels.value = emptyMap()
        _textInput.value = TextInputState(false, 0, 0)
        _pointerLockRequested.value = false
    }

    private inline fun withHandle(block: (Long) -> Unit) {
        val h = handle
        if (h != 0L) block(h)
    }

    fun setWindow(slot: Int, surface: Surface?, width: Int, height: Int) =
        withHandle { nativeSetWindow(it, slot, surface, width, height) }

    fun setOutputInfo(slot: Int, info: OutputInfo) = withHandle {
        nativeSetOutputInfo(
            it, slot, info.refreshMilliHz, info.physicalWidthMm, info.physicalHeightMm,
            info.scale120, info.renderDivisor120, info.description,
        )
    }

    fun setVisible(slot: Int, visible: Boolean) = withHandle { nativeSetVisible(it, slot, visible) }
    fun setSlotExists(slot: Int, exists: Boolean) = withHandle { nativeSetSlotExists(it, slot, exists) }
    fun vsync(slot: Int, frameTimeNanos: Long) = withHandle { nativeVsync(it, slot, frameTimeNanos) }

    fun touch(action: Int, id: Int, x: Float, y: Float) = withHandle { nativeTouch(it, action, id, x, y) }
    fun pointerMotion(x: Float, y: Float) = withHandle { nativePointerMotion(it, x, y) }
    fun pointerRelative(dx: Float, dy: Float, udx: Float = dx, udy: Float = dy) =
        withHandle { nativePointerRelative(it, dx, dy, udx, udy) }
    fun pointerButton(button: Int, pressed: Boolean) = withHandle { nativePointerButton(it, button, pressed) }
    fun pointerAxis(axis: Int, value: Float, discrete120: Int) =
        withHandle { nativePointerAxis(it, axis, value, discrete120) }
    fun pointerFrame() = withHandle { nativePointerFrame(it) }
    fun pointerLeave() = withHandle { nativePointerLeave(it) }
    fun pointerLockActive(active: Boolean) = withHandle { nativePointerLockActive(it, active) }
    fun key(evdev: Int, pressed: Boolean) = withHandle { nativeKey(it, evdev, pressed) }
    fun keyboardFocus(slot: Int, focused: Boolean) = withHandle { nativeKeyboardFocus(it, slot, focused) }
    fun tablet(tool: Int, action: Int, x: Float, y: Float, pressure: Float, tiltX: Float, tiltY: Float, buttons: Int) =
        withHandle { nativeTablet(it, tool, action, x, y, pressure, tiltX, tiltY, buttons) }
    fun imeCommit(text: String) = withHandle { nativeImeCommit(it, text) }
    fun imePreedit(text: String, begin: Int, end: Int) = withHandle { nativeImePreedit(it, text, begin, end) }
    fun imeDelete(before: Int, after: Int) = withHandle { nativeImeDelete(it, before, after) }
    fun setHostClipboard(text: String) = withHandle { nativeSetHostClipboard(it, text) }
    fun reloadKeymap() = withHandle { nativeReloadKeymap(it) }
    fun dumpStats() = withHandle { nativeDumpStats(it) }

    /** Writes buffers.txt and a small picture of each host buffer into [dir] (server thread, shortly after). */
    fun dumpBuffers(dir: String) = withHandle { nativeDumpBuffers(it, dir) }

    /** Frame counters per screen, one line each; empty when the host is not running. */
    fun statsText(): String {
        val h = handle
        return if (h != 0L) nativeStatsText(h) ?: "" else ""
    }

    /** Spike S6: how this phone's gralloc lays out hardware buffers. */
    fun hostChecks(): String =
        if (libraryLoaded) runCatching { nativeHostChecks() }.getOrNull() ?: "(no result)" else "native library missing"

    // ------------------------------------------------ callbacks (server thread)

    @Suppress("unused") // called from JNI
    private fun onToplevel(slot: Int, title: String, appId: String, mapped: Boolean) {
        _toplevels.value = _toplevels.value + (slot to Toplevel(slot, title, appId, mapped))
        if (!mapped) _firstFrame.value = false
    }

    @Suppress("unused")
    private fun onTextInput(enabled: Boolean, purpose: Int, hint: Int) {
        _textInput.value = TextInputState(enabled, purpose, hint)
    }

    @Suppress("unused")
    private fun onGuestClipboard(text: String) {
        onGuestClipboardText?.invoke(text)
    }

    @Suppress("unused")
    private fun onPointerLockRequest(locked: Boolean) {
        _pointerLockRequested.value = locked
    }

    @Suppress("unused")
    private fun onClientsChanged(count: Int) {
        _clients.value = count
    }

    @Suppress("unused")
    private fun onFirstFrame(slot: Int) {
        if (slot == 0) _firstFrame.value = true
    }

    @Suppress("unused")
    private fun onStopped() {
        _running.value = false
    }

    // ------------------------------------------------------------ natives

    private external fun nativeCreate(socket: String, keymap: String?, flags: Int, logLevel: Int): Long
    private external fun nativeDestroy(handle: Long)
    private external fun nativeSetWindow(handle: Long, slot: Int, surface: Surface?, width: Int, height: Int)
    private external fun nativeSetOutputInfo(
        handle: Long, slot: Int, refreshMilliHz: Int, physWidthMm: Int, physHeightMm: Int,
        scale120: Int, renderDivisor120: Int, description: String?,
    )
    private external fun nativeSetVisible(handle: Long, slot: Int, visible: Boolean)
    private external fun nativeSetSlotExists(handle: Long, slot: Int, exists: Boolean)
    private external fun nativeVsync(handle: Long, slot: Int, frameTimeNanos: Long)
    private external fun nativeTouch(handle: Long, action: Int, id: Int, x: Float, y: Float)
    private external fun nativePointerMotion(handle: Long, x: Float, y: Float)
    private external fun nativePointerRelative(handle: Long, dx: Float, dy: Float, udx: Float, udy: Float)
    private external fun nativePointerButton(handle: Long, button: Int, pressed: Boolean)
    private external fun nativePointerAxis(handle: Long, axis: Int, value: Float, discrete120: Int)
    private external fun nativePointerFrame(handle: Long)
    private external fun nativePointerLeave(handle: Long)
    private external fun nativePointerLockActive(handle: Long, active: Boolean)
    private external fun nativeKey(handle: Long, evdev: Int, pressed: Boolean)
    private external fun nativeKeyboardFocus(handle: Long, slot: Int, focused: Boolean)
    private external fun nativeTablet(
        handle: Long, tool: Int, action: Int, x: Float, y: Float,
        pressure: Float, tiltX: Float, tiltY: Float, buttons: Int,
    )
    private external fun nativeImeCommit(handle: Long, text: String)
    private external fun nativeImePreedit(handle: Long, text: String, begin: Int, end: Int)
    private external fun nativeImeDelete(handle: Long, before: Int, after: Int)
    private external fun nativeSetHostClipboard(handle: Long, text: String)
    private external fun nativeReloadKeymap(handle: Long)
    private external fun nativeDumpStats(handle: Long)
    private external fun nativeDumpBuffers(handle: Long, dir: String)
    private external fun nativeStatsText(handle: Long): String?

    @JvmStatic private external fun nativeHostChecks(): String?
}

/** What the host tells the guest about one screen. */
data class OutputInfo(
    val refreshMilliHz: Int,
    val physicalWidthMm: Int,
    val physicalHeightMm: Int,
    /** Display density as a scale, in 1/120 units (2.5x = 300). Passed to the guest helper. */
    val scale120: Int,
    /** 120 renders at full resolution; 240 at half the width and height. */
    val renderDivisor120: Int,
    val description: String,
)
