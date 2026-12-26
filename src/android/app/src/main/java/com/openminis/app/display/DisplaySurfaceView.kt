package com.openminis.app.display

import android.annotation.SuppressLint
import android.content.Context
import android.os.SystemClock
import android.text.InputType
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceView
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import android.view.inputmethod.InputMethodManager

/**
 * The surface the guest desktop is shown on. It also is the target of the
 * Android soft keyboard: committed and composing text goes to the guest
 * helper as text-input (so CJK and emoji work) while a guest text field is
 * focused, and is typed as US-layout key presses otherwise.
 */
@SuppressLint("ViewConstructor")
class DisplaySurfaceView(context: Context, private val input: DisplayInputController) : SurfaceView(context) {

    init {
        isFocusable = true
        isFocusableInTouchMode = true
        // the guest draws its own cursor (WLR_NO_HARDWARE_CURSORS=1)
        pointerIcon = android.view.PointerIcon.getSystemIcon(context, android.view.PointerIcon.TYPE_NULL)
    }

    /** True while the guest helper reports a focused text-input field. */
    @Volatile var textInputMode: Boolean = false
        set(value) {
            if (field == value) return
            field = value
            imm()?.restartInput(this)
        }

    private fun imm(): InputMethodManager? = context.getSystemService(InputMethodManager::class.java)

    fun showKeyboard() {
        requestFocus()
        imm()?.showSoftInput(this, InputMethodManager.SHOW_IMPLICIT)
    }

    fun hideKeyboard() {
        imm()?.hideSoftInputFromWindow(windowToken, 0)
    }

    override fun onCheckIsTextEditor(): Boolean = true

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
        outAttrs.inputType = if (textInputMode) {
            InputType.TYPE_CLASS_TEXT
        } else {
            // key mode: no autocorrect or suggestions, every key arrives at once
            InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD or
                InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        }
        outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_FULLSCREEN or EditorInfo.IME_FLAG_NO_EXTRACT_UI or
            EditorInfo.IME_ACTION_NONE
        return GuestInputConnection()
    }

    private inner class GuestInputConnection : BaseInputConnection(this@DisplaySurfaceView, false) {
        private var composing: String = ""

        override fun commitText(text: CharSequence?, newCursorPosition: Int): Boolean {
            val t = text?.toString().orEmpty()
            composing = ""
            if (t.isEmpty()) return true
            if (textInputMode) WaylandHost.imeCommit(t) else input.typeText(t)
            return true
        }

        override fun setComposingText(text: CharSequence?, newCursorPosition: Int): Boolean {
            val t = text?.toString().orEmpty()
            composing = t
            if (textInputMode) WaylandHost.imePreedit(t, t.toByteArray().size, t.toByteArray().size)
            return true
        }

        override fun finishComposingText(): Boolean {
            val t = composing
            composing = ""
            if (t.isNotEmpty()) {
                if (textInputMode) WaylandHost.imeCommit(t) else input.typeText(t)
            }
            return true
        }

        override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
            if (textInputMode) {
                WaylandHost.imeDelete(beforeLength, afterLength)
            } else {
                repeat(beforeLength.coerceAtMost(64)) { input.tapKey(BACKSPACE) }
                repeat(afterLength.coerceAtMost(64)) { input.tapKey(DELETE) }
            }
            return true
        }

        override fun sendKeyEvent(event: KeyEvent): Boolean {
            input.onKeyEvent(event)
            return true
        }
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean =
        input.onKeyEvent(event) || super.onKeyDown(keyCode, event)

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean =
        input.onKeyEvent(event) || super.onKeyUp(keyCode, event)

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(event: MotionEvent): Boolean = input.onTouchEvent(event)

    override fun onGenericMotionEvent(event: MotionEvent): Boolean =
        input.onGenericMotionEvent(event) || super.onGenericMotionEvent(event)

    override fun onCapturedPointerEvent(event: MotionEvent): Boolean = input.onCapturedPointerEvent(event)

    override fun onPointerCaptureChange(hasCapture: Boolean) {
        input.onPointerCaptureChange(hasCapture)
    }

    companion object {
        const val BACKSPACE = 14
        const val DELETE = 111

        fun now(): Long = SystemClock.uptimeMillis()
    }
}
