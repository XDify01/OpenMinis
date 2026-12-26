package com.openminis.app.ui.terminal.termux

import com.termux.terminal.TerminalColors
import java.util.Properties

/**
 * The app's terminal palette, applied to Termux's process-wide color scheme
 * before any emulator is made. Termux's default is the same xterm-256 table
 * except the dim blue (Termux uses cornflower #6495ed) and the white default
 * foreground; these keep the colors the app's own renderer drew (xterm's
 * #0000ee blue, #cccccc text on black, matching iOS).
 */
object TerminalColorsSetup {

    @Volatile
    private var applied = false

    fun ensure() {
        if (applied) return
        synchronized(this) {
            if (applied) return
            val p = Properties()
            p["color4"] = "#0000ee"
            p["foreground"] = "#cccccc"
            p["background"] = "#000000"
            p["cursor"] = "#cccccc"
            TerminalColors.COLOR_SCHEME.updateWith(p)
            applied = true
        }
    }
}
