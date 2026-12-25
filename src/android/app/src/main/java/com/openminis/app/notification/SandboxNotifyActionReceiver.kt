// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.notification

import android.app.NotificationManager
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import com.openminis.app.logging.AppLogger
import com.openminis.app.sandbox.ExecutionCoordinator
import com.openminis.app.sandbox.hostbridge.GuestHookCommand
import com.openminis.app.sandbox.hostbridge.HostEventHooks
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull

/**
 * A tap on a `minis-notify` action button: look the token up, dismiss the
 * notification and run the stored guest command in its own shell, mounted
 * with the posting chat's `/var/minis` dirs. Not exported (manifest).
 */
class SandboxNotifyActionReceiver : BroadcastReceiver() {

    override fun onReceive(context: Context, intent: Intent) {
        if (intent.action != SandboxNotifyActions.ACTION) return
        val token = intent.getStringExtra(SandboxNotifyActions.EXTRA_TOKEN).orEmpty()
        val stored = SandboxNotifyActions.lookup(context, token)
        if (stored == null) {
            AppLogger.warning(TAG, "ignored unknown or expired action token")
            return
        }
        val notificationId = intent.getIntExtra(SandboxNotifyActions.EXTRA_NOTIFICATION_ID, -1)
        if (notificationId >= 0) {
            (context.getSystemService(Context.NOTIFICATION_SERVICE) as? NotificationManager)?.cancel(notificationId)
        }
        val line = GuestHookCommand.invocation(stored.command, mapOf("MINIS_HOOK" to "notify-action"))
        val pending = goAsync()
        val run = scope.launch {
            try {
                AppLogger.info(TAG, "run ${stored.command} (session=${stored.session})")
                val result = ExecutionCoordinator.execute(
                    sessionId = HostEventHooks.dispatchSessionId(stored.session),
                    command = line,
                    timeout = ACTION_TIMEOUT_MS,
                    fsSessionId = stored.session,
                )
                AppLogger.info(TAG, "action exit=${result.exitCode}")
            } catch (t: Throwable) {
                AppLogger.warning(TAG, "action failed: ${t.message}")
            }
        }
        // Release the broadcast well inside the receiver timeout; the command
        // goes on in its shell either way.
        scope.launch {
            withTimeoutOrNull(RECEIVER_HOLD_MS) { run.join() }
            pending.finish()
        }
    }

    companion object {
        private const val TAG = "SandboxNotifyAction"

        /** How long the tapped command may run. */
        private const val ACTION_TIMEOUT_MS = 120_000L

        /** How long the broadcast is held open (goAsync) while the command starts. */
        private const val RECEIVER_HOLD_MS = 8_000L
        private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    }
}
