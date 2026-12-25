// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.notification

import android.content.Context
import com.openminis.app.sandbox.hostbridge.GuestHookCommand
import org.json.JSONObject
import java.util.UUID

/**
 * Commands behind `minis-notify` action buttons.
 *
 * The notification's PendingIntent carries only a random token; the command
 * itself stays in this app's SharedPreferences. So even a forged broadcast
 * (the receiver is not exported anyway) cannot bring its own command, and
 * every stored command already passed [GuestHookCommand.normalize].
 */
object SandboxNotifyActions {
    const val ACTION = "com.openminis.app.action.SANDBOX_NOTIFY"
    const val EXTRA_TOKEN = "token"
    const val EXTRA_NOTIFICATION_ID = "notification_id"

    private const val PREFS = "sandbox_notify_actions"

    /** Tokens kept; older ones (long-dismissed notifications) are dropped. */
    const val MAX_TOKENS = 200

    data class Stored(val command: String, val session: String?, val createdMs: Long)

    /** Store [command] (already normalised or not) and return its token, or null when the command is refused. */
    fun register(context: Context, session: String?, command: String, nowMs: Long = System.currentTimeMillis()): String? {
        val cmd = GuestHookCommand.normalize(command) ?: return null
        val token = newToken()
        val prefs = context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        synchronized(this) {
            val all = prefs.all.mapNotNull { (k, v) -> (v as? String)?.let { k to it } }.toMap()
            val drop = tokensToDrop(all.mapValues { decode(it.value)?.createdMs ?: 0L }, MAX_TOKENS - 1)
            prefs.edit().apply {
                drop.forEach { remove(it) }
                putString(token, encode(Stored(cmd, session, nowMs)))
            }.apply()
        }
        return token
    }

    fun lookup(context: Context, token: String): Stored? {
        if (!isToken(token)) return null
        val raw = context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString(token, null)
        return decode(raw)
    }

    fun forget(context: Context, tokens: Collection<String>) {
        if (tokens.isEmpty()) return
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().apply {
            tokens.forEach { remove(it) }
        }.apply()
    }

    // ── pure helpers (unit tested) ────────────────────────────────────────

    private val TOKEN = Regex("^act_[0-9a-f]{20}$")

    fun newToken(): String = "act_" + UUID.randomUUID().toString().replace("-", "").take(20)

    fun isToken(s: String): Boolean = TOKEN.matches(s)

    fun encode(s: Stored): String =
        JSONObject().put("cmd", s.command).put("session", s.session ?: JSONObject.NULL).put("ts", s.createdMs).toString()

    /** Null for anything that is not a stored entry or no longer passes the command check. */
    fun decode(raw: String?): Stored? {
        if (raw.isNullOrBlank()) return null
        val obj = runCatching { JSONObject(raw) }.getOrNull() ?: return null
        val cmd = GuestHookCommand.normalize(obj.optString("cmd")) ?: return null
        val session = if (obj.isNull("session")) null else obj.optString("session").ifBlank { null }
        return Stored(cmd, session, obj.optLong("ts", 0L))
    }

    /** The oldest tokens to drop so at most [keep] remain. */
    fun tokensToDrop(createdByToken: Map<String, Long>, keep: Int): List<String> {
        val excess = createdByToken.size - keep.coerceAtLeast(0)
        if (excess <= 0) return emptyList()
        return createdByToken.entries.sortedWith(compareBy({ it.value }, { it.key })).take(excess).map { it.key }
    }
}
