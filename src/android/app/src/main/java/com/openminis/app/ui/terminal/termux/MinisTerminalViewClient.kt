package com.openminis.app.ui.terminal.termux

import android.content.Context
import android.util.Log
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.inputmethod.InputMethodManager
import com.termux.view.TerminalView
import com.termux.view.TerminalViewClient
import com.termux.view.TerminalViewSession

/**
 * Hosts Termux's [TerminalView] for the terminal screen: rendering, touch
 * scrolling and fling, long-press selection with Copy / Paste, pinch zoom,
 * hardware keys and the soft keyboard all come from Termux. This file only
 * wires the app's choices into it (JetBrains Mono, the accessory bar's Ctrl
 * key, when the keyboard shows).
 */
class MinisTerminalViewClient(
    private val context: Context,
    /** The accessory bar's one-shot Ctrl: read (and cleared) by the next key. */
    private val consumeCtrl: () -> Boolean,
    private val onFontSizeChange: (deltaSp: Int) -> Unit,
) : TerminalViewClient {

    var view: TerminalView? = null

    fun showKeyboard() {
        val v = view ?: return
        v.requestFocus()
        val imm = context.getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager ?: return
        imm.showSoftInput(v, 0)
    }

    fun hideKeyboard() {
        val v = view ?: return
        val imm = context.getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager
        imm?.hideSoftInputFromWindow(v.windowToken, 0)
        v.clearFocus()
    }

    /** Termux's own pinch handling: one font step per 10% of pinch. */
    override fun onScale(scale: Float): Float {
        if (scale < 0.9f || scale > 1.1f) {
            onFontSizeChange(if (scale > 1f) 1 else -1)
            return 1.0f
        }
        return scale
    }

    override fun onSingleTapUp(e: MotionEvent?) = showKeyboard()
    override fun shouldBackButtonBeMappedToEscape() = false
    override fun shouldEnforceCharBasedInput() = false
    override fun shouldUseCtrlSpaceWorkaround() = false
    override fun isTerminalViewSelected() = true
    override fun copyModeChanged(copyMode: Boolean) {}
    override fun onKeyDown(keyCode: Int, e: KeyEvent?, session: TerminalViewSession?) = false
    override fun onKeyUp(keyCode: Int, e: KeyEvent?) = false
    override fun onLongPress(event: MotionEvent?) = false
    override fun readControlKey() = consumeCtrl()
    override fun readAltKey() = false
    override fun readShiftKey() = false
    override fun readFnKey() = false
    override fun onCodePoint(codePoint: Int, ctrlDown: Boolean, session: TerminalViewSession?) = false

    override fun onEmulatorSet() {
        val v = view ?: return
        v.setTerminalCursorBlinkerRate(CURSOR_BLINK_MS)
        v.setTerminalCursorBlinkerState(true, true)
    }

    override fun logError(tag: String?, message: String?) { Log.e(tag ?: TAG, message ?: "") }
    override fun logWarn(tag: String?, message: String?) { Log.w(tag ?: TAG, message ?: "") }
    override fun logInfo(tag: String?, message: String?) { Log.i(tag ?: TAG, message ?: "") }
    override fun logDebug(tag: String?, message: String?) { Log.d(tag ?: TAG, message ?: "") }
    override fun logVerbose(tag: String?, message: String?) { Log.v(tag ?: TAG, message ?: "") }
    override fun logStackTraceWithMessage(tag: String?, message: String?, e: Exception?) { Log.e(tag ?: TAG, message ?: "", e) }
    override fun logStackTrace(tag: String?, e: Exception?) { Log.e(tag ?: TAG, "", e) }

    companion object {
        private const val TAG = "TerminalView"
        /** The app's own renderer blinked every 500 ms. */
        const val CURSOR_BLINK_MS = 500
    }
}
