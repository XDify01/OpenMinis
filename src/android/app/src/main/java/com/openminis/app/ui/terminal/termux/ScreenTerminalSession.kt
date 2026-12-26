package com.openminis.app.ui.terminal.termux

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.widget.Toast
import com.openminis.app.R
import com.termux.terminal.TerminalEmulator
import com.termux.view.TerminalView
import com.termux.view.TerminalViewSession
import java.lang.ref.WeakReference

/**
 * What the terminal screen's [TerminalView] draws: a Termux [TerminalEmulator]
 * fed from the app's own PTY session.
 *
 * The app keeps its own `sandbox.TerminalSession` (PRoot launch, environment,
 * per-chat mounts, the seccomp retry) and passes its output to [feed]; keys
 * and the emulator's replies go back through [toPty]. Everything here runs on
 * the main thread, like Termux's own session, so the view never draws a
 * half-applied chunk.
 *
 * The emulator is made on the view's first layout, when the size in cells is
 * known; [onSized] reports that and every later size, so the shell can start
 * at the right size and get SIGWINCH after. Output that arrives before then is
 * held and replayed.
 */
class ScreenTerminalSession(
    context: Context,
    private val toPty: (ByteArray) -> Unit,
    private val onSized: (cols: Int, rows: Int) -> Unit,
    private val transcriptRows: Int = TerminalEmulator.DEFAULT_TERMINAL_TRANSCRIPT_ROWS,
) : TerminalViewSession() {

    private val appContext = context.applicationContext
    private val osc = MinisOscWatcher { url, float ->
        // The interactive terminal belongs to no chat (see MinisOpenUrlBroker.offer).
        com.openminis.app.terminal.MinisOpenUrlBroker.offer(url, null, float)
    }

    private var em: TerminalEmulator? = null
    private val pending = ArrayList<ByteArray>()
    private var pendingBytes = 0
    private var viewRef: WeakReference<TerminalView>? = null

    init {
        TerminalColorsSetup.ensure()
    }

    /** The view to refresh after output; set by the screen. */
    fun attachView(view: TerminalView?) {
        viewRef = view?.let { WeakReference(it) }
    }

    override fun getEmulator(): TerminalEmulator? = em

    /** [getEmulator] for Kotlin callers: null until the view first lays out. */
    val currentEmulator: TerminalEmulator? get() = em

    override fun updateSize(columns: Int, rows: Int, cellWidthPixels: Int, cellHeightPixels: Int) {
        val current = em
        if (current == null) {
            val created = TerminalEmulator(this, columns, rows, cellWidthPixels, cellHeightPixels, transcriptRows, QuietTerminalClient)
            em = created
            if (pending.isNotEmpty()) {
                for (chunk in pending) created.append(chunk, chunk.size)
                pending.clear()
                pendingBytes = 0
            }
        } else {
            current.resize(columns, rows, cellWidthPixels, cellHeightPixels)
        }
        onSized(columns, rows)
    }

    /** PTY output. Main thread only. */
    fun feed(bytes: ByteArray) {
        if (bytes.isEmpty()) return
        osc.scan(bytes)
        val current = em
        if (current == null) {
            // Before the first layout. Bounded: a screen that never lays out
            // must not grow without limit.
            if (pendingBytes + bytes.size <= MAX_PENDING_BYTES) {
                pending += bytes
                pendingBytes += bytes.size
            }
            return
        }
        current.append(bytes, bytes.size)
        viewRef?.get()?.onScreenUpdated()
    }

    /** Full reset (RIS): clears the screen and the scrollback. */
    fun clearScreen() = feed(RIS)

    override fun write(data: ByteArray, offset: Int, count: Int) {
        if (count <= 0) return
        toPty(data.copyOfRange(offset, offset + count))
    }

    override fun titleChanged(oldTitle: String?, newTitle: String?) {}

    /** Selection "Copy", and OSC 52 from programs in the shell. */
    override fun onCopyTextToClipboard(text: String?) {
        if (text.isNullOrEmpty()) return
        copyToClipboard(appContext, text, R.string.image_copied_toast)
    }

    override fun onPasteTextFromClipboard() {
        val current = em ?: return
        val cb = appContext.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager ?: return
        val text = cb.primaryClip?.takeIf { it.itemCount > 0 }?.getItemAt(0)?.coerceToText(appContext)?.toString()
        if (!text.isNullOrEmpty()) current.paste(text)
    }

    override fun onBell() {}

    override fun onColorsChanged() {
        viewRef?.get()?.invalidate()
    }

    companion object {
        private val RIS = byteArrayOf(0x1B, 'c'.code.toByte())
        private const val MAX_PENDING_BYTES = 1 shl 20

        /**
         * A clip goes through Binder (about 1 MB a transaction), so a very
         * long history can be refused: that is reported instead of crashing.
         */
        fun copyToClipboard(context: Context, text: String, doneMessage: Int): Boolean =
            runCatching {
                val cb = context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                cb.setPrimaryClip(ClipData.newPlainText("Minis Shell", text))
            }.onSuccess {
                Toast.makeText(context, doneMessage, Toast.LENGTH_SHORT).show()
            }.onFailure {
                com.openminis.app.logging.AppLogger.error("TerminalScreen", "copy (${text.length} chars) failed: $it")
                Toast.makeText(
                    context,
                    context.getString(R.string.image_copy_failed_toast, it.message ?: it.javaClass.simpleName),
                    Toast.LENGTH_SHORT,
                ).show()
            }.isSuccess
    }
}
