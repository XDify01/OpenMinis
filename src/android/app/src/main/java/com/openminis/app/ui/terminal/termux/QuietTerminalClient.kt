package com.openminis.app.ui.terminal.termux

import com.termux.terminal.TerminalEmulator
import com.termux.terminal.TerminalSession
import com.termux.terminal.TerminalSessionClient

/**
 * The [TerminalSessionClient] the app's emulators get. Termux reports every
 * escape sequence it does not know (`SGR unknown code`, unknown OSC numbers
 * such as the app's own 1337) through its client, and falls back to logcat
 * without one; programs send those all the time, so only errors are kept.
 * The session callbacks are Termux's own session's and never come here.
 */
internal object QuietTerminalClient : TerminalSessionClient {
    private const val TAG = "TermuxEmulator"

    override fun onTextChanged(changedSession: TerminalSession) {}
    override fun onTitleChanged(changedSession: TerminalSession) {}
    override fun onSessionFinished(finishedSession: TerminalSession) {}
    override fun onCopyTextToClipboard(session: TerminalSession, text: String?) {}
    override fun onPasteTextFromClipboard(session: TerminalSession?) {}
    override fun onBell(session: TerminalSession) {}
    override fun onColorsChanged(session: TerminalSession) {}
    override fun onTerminalCursorStateChange(state: Boolean) {}
    override fun getTerminalCursorStyle(): Int? = TerminalEmulator.DEFAULT_TERMINAL_CURSOR_STYLE

    override fun logError(tag: String?, message: String?) {
        runCatching { android.util.Log.e(tag ?: TAG, message ?: "") }
    }
    override fun logWarn(tag: String?, message: String?) {}
    override fun logInfo(tag: String?, message: String?) {}
    override fun logDebug(tag: String?, message: String?) {}
    override fun logVerbose(tag: String?, message: String?) {}
    override fun logStackTraceWithMessage(tag: String?, message: String?, e: Exception?) {
        runCatching { android.util.Log.e(tag ?: TAG, message ?: "", e) }
    }
    override fun logStackTrace(tag: String?, e: Exception?) {
        runCatching { android.util.Log.e(tag ?: TAG, "", e) }
    }
}
