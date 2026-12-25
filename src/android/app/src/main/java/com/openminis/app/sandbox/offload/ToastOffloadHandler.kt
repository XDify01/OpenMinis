// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.offload

import android.content.Context
import android.os.Handler
import android.os.Looper
import android.widget.Toast
import com.openminis.app.sandbox.NativeOffloadHandler
import com.openminis.app.sandbox.NativeOffloadRequest
import com.openminis.app.sandbox.NativeOffloadResult
import org.json.JSONObject

/**
 * `minis-toast <text>` - a short Android toast from the sandbox. Harmless UI,
 * not gated. Toasts must be shown from the main looper.
 */
class ToastOffloadHandler(private val context: Context) : NativeOffloadHandler {
    override fun handle(request: NativeOffloadRequest): NativeOffloadResult {
        val args = OffloadArgs(request.argv.drop(1), setOf("long"))
        if (args.hasFlag("h", "help")) return NativeOffloadResult(0, HELP)
        val text = HostBridgeArgs.toastText(args.positional, args.get("text"))
            ?: return NativeOffloadResult(2, "minis-toast: missing <text>\n$HELP")
        val shown = text.take(MAX_CHARS)
        val long = args.hasFlag("long")
        val app = context.applicationContext
        Handler(Looper.getMainLooper()).post {
            Toast.makeText(app, shown, if (long) Toast.LENGTH_LONG else Toast.LENGTH_SHORT).show()
        }
        val body = JSONObject().put("ok", true).put("text", shown).put("duration", if (long) "long" else "short")
        return NativeOffloadResult(0, OffloadOutput.formatBody(body.toString(), args) + "\n")
    }

    companion object {
        private const val MAX_CHARS = 500
        private const val HELP = """minis-toast — show a short Android toast

Usage:
  minis-toast <text...>
  minis-toast --text "<text>" [--long]

Notes:
  - Shown over whatever is on screen; Android may hide toasts from an app in
    the background on some versions. Use minis-notify for anything that must
    be seen later.
"""
    }
}
