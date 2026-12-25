// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.offload

import android.Manifest
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.os.Build
import androidx.core.app.NotificationCompat
import androidx.core.content.ContextCompat
import com.openminis.app.R
import com.openminis.app.notification.NotificationPermissionFlow
import com.openminis.app.notification.SandboxNotifyActionReceiver
import com.openminis.app.notification.SandboxNotifyActions
import com.openminis.app.offload.OffloadPermissionManager
import com.openminis.app.offload.ScheduledNotificationReceiver
import com.openminis.app.sandbox.ExecutionCoordinator
import com.openminis.app.sandbox.NativeOffloadHandler
import com.openminis.app.sandbox.NativeOffloadRequest
import com.openminis.app.sandbox.NativeOffloadResult
import kotlinx.coroutines.runBlocking
import org.json.JSONArray
import org.json.JSONObject
import java.util.UUID

/**
 * `minis-notify` - post a notification from the sandbox, optionally with up
 * to three action buttons that run a guest command when tapped (see
 * [SandboxNotifyActions] for what such a command may be). The intent of a
 * button carries only a token; the command stays on the host.
 */
class MinisNotifyOffloadHandler(private val context: Context) : NativeOffloadHandler {

    override fun handle(request: NativeOffloadRequest): NativeOffloadResult {
        val args = OffloadArgs(request.argv.drop(1), setOf("silent"))
        if (args.hasFlag("h", "help") || args.positional.firstOrNull() == "help") {
            return NativeOffloadResult(0, HELP)
        }
        return try {
            when (val sub = args.positional.firstOrNull() ?: "post") {
                "post", "send" -> post(request, args)
                "cancel" -> cancel(args)
                else -> error(2, "invalid_args", "unknown subcommand '$sub'", args, withHelp = true)
            }
        } catch (t: Throwable) {
            error(1, "notify_failed", t.message ?: "unknown", args)
        }
    }

    private fun post(request: NativeOffloadRequest, args: OffloadArgs): NativeOffloadResult {
        val title = args.get("title") ?: args.positional.getOrNull(1)
            ?: return error(2, "invalid_args", "--title is required", args, withHelp = true)
        val body = args.get("body", "message") ?: args.positional.drop(2).joinToString(" ")
        val actions = when (val parsed = HostBridgeArgs.notifyActions { args.get(it) }) {
            is HostBridgeArgs.Either.Left -> return error(2, "invalid_args", parsed.value, args)
            is HostBridgeArgs.Either.Right -> parsed.value
        }
        permissionProblem(args)?.let { return it }

        val owner = request.sessionId?.let { ExecutionCoordinator.mountedSessionIdFor(it) }
        val notifId = args.getInt("id")?.takeIf { it >= 0 } ?: (UUID.randomUUID().hashCode() and 0x7FFFFFFF)
        val tokens = mutableListOf<String>()
        val builder = NotificationCompat.Builder(context, CHANNEL_ID)
            .setSmallIcon(R.mipmap.ic_launcher)
            .setContentTitle(title.take(80))
            .setContentText(body.take(240))
            .setStyle(NotificationCompat.BigTextStyle().bigText(body.take(2000)))
            .setAutoCancel(true)
            .setSilent(args.hasFlag("silent"))
            .setContentIntent(ScheduledNotificationReceiver.contentIntentFor(context, notifId))
        for ((i, act) in actions.withIndex()) {
            val token = SandboxNotifyActions.register(context, owner, act.command)
            if (token == null) {
                SandboxNotifyActions.forget(context, tokens)
                val (_, key) = HostBridgeArgs.actionKeys(i + 1)
                return error(
                    2,
                    "command_refused",
                    "--$key must be one program under /var/minis/ (or a minis-* / android-* CLI) " +
                        "plus plain words: no shell syntax, quotes or redirection",
                    args,
                )
            }
            tokens += token
            val intent = Intent(context, SandboxNotifyActionReceiver::class.java).apply {
                action = SandboxNotifyActions.ACTION
                putExtra(SandboxNotifyActions.EXTRA_TOKEN, token)
                putExtra(SandboxNotifyActions.EXTRA_NOTIFICATION_ID, notifId)
            }
            val pi = PendingIntent.getBroadcast(
                context,
                token.hashCode(),
                intent,
                PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
            )
            builder.addAction(0, act.label, pi)
        }
        ensureChannel()
        val nm = context.getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        nm.notify(notifId, builder.build())
        val json = JSONObject()
            .put("ok", true)
            .put("id", notifId)
            .put("title", title)
            .put("actions", JSONArray(actions.map { JSONObject().put("label", it.label).put("command", it.command) }))
        if (actions.isNotEmpty()) {
            json.put("note", "a tapped button runs its command in a separate shell with this chat's /var/minis; its output is not shown")
        }
        return NativeOffloadResult(0, OffloadOutput.formatBody(json.toString(2), args) + "\n")
    }

    private fun cancel(args: OffloadArgs): NativeOffloadResult {
        val id = args.getInt("id") ?: return error(2, "invalid_args", "cancel needs --id <id from post>", args)
        (context.getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager).cancel(id)
        return NativeOffloadResult(0, OffloadOutput.formatBody(JSONObject().put("ok", true).put("id", id).toString(), args) + "\n")
    }

    /** Android 13+: POST_NOTIFICATIONS, asked through the app's usual flow. Null when allowed. */
    private fun permissionProblem(args: OffloadArgs): NativeOffloadResult? {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU) return null
        if (ContextCompat.checkSelfPermission(context, Manifest.permission.POST_NOTIFICATIONS) ==
            PackageManager.PERMISSION_GRANTED
        ) {
            return null
        }
        return when (runBlocking { NotificationPermissionFlow.ensure(context) }) {
            OffloadPermissionManager.AndroidPermissionResult.GRANTED -> null
            OffloadPermissionManager.AndroidPermissionResult.DENIED ->
                error(77, "permission_denied", "The user declined the notification permission.", args)
            else -> error(77, "timeout", "Timed out waiting for the user to answer the notification permission prompt.", args)
        }
    }

    private fun ensureChannel() {
        val nm = context.getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        if (nm.getNotificationChannel(CHANNEL_ID) == null) {
            nm.createNotificationChannel(
                NotificationChannel(CHANNEL_ID, CHANNEL_NAME, NotificationManager.IMPORTANCE_DEFAULT),
            )
        }
    }

    private fun error(code: Int, kind: String, message: String, args: OffloadArgs, withHelp: Boolean = false): NativeOffloadResult {
        val body = JSONObject().put("error", kind).put("message", "minis-notify: $message").toString()
        return NativeOffloadResult(code, OffloadOutput.formatBody(body, args) + "\n" + if (withHelp) HELP else "")
    }

    companion object {
        private const val CHANNEL_ID = "minis_sandbox_notify"
        private const val CHANNEL_NAME = "Sandbox scripts"
        private const val HELP = """minis-notify — post a notification with optional action buttons

Usage:
  minis-notify [post] --title TEXT [--body TEXT] [--id N] [--silent]
      [--action-label L --action-command CMD]
      [--action-label-2 L --action-command-2 CMD]
      [--action-label-3 L --action-command-3 CMD]
  minis-notify cancel --id N

Action commands:
  CMD is one program plus plain words, run when the button is tapped:
  a path under /var/minis/ (relative = this chat's workspace) or a
  minis-* / android-* CLI by name. No shell syntax, quotes,
  pipes, redirection or variables. It runs in its own shell with this
  chat's /var/minis and gets MINIS_HOOK=notify-action; its output is not
  shown anywhere, so have it write a file or call minis-notify itself.

Examples:
  minis-notify --title "Build done" --body "app.apk is ready"
  minis-notify --title "Backup?" --action-label "Run now" \
      --action-command /var/minis/shared/hooks/backup.sh
  minis-notify --id 42 --title "Progress" --body "60%" --silent
"""
    }
}
