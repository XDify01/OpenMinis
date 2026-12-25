// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.hostbridge

import android.content.Context
import com.openminis.app.logging.AppLogger
import com.openminis.app.sandbox.ExecutionCoordinator
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch

/**
 * Guest commands registered with `minis-on-event` against an Android event
 * (see [HostEvents]). Stored in SharedPreferences, so they survive restarts;
 * they fire while the app process is alive (the event receivers are
 * registered at runtime, as Android requires for most of these broadcasts).
 *
 * The bookkeeping is [HostEventHookTable]; this object only persists it and
 * runs the hooks.
 */
object HostEventHooks {

    private const val TAG = "HostEventHooks"
    private const val PREFS = "host_event_hooks"
    private const val KEY = "hooks_json"

    /** How long one hook may run. */
    private const val HOOK_TIMEOUT_MS = 120_000L

    @Volatile private var app: Context? = null
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)

    fun init(context: Context) {
        app = context.applicationContext
    }

    @Synchronized
    fun table(): HostEventHookTable {
        val ctx = app ?: return HostEventHookTable()
        val raw = ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString(KEY, null)
        return HostEventHookTable.fromJson(raw)
    }

    @Synchronized
    fun register(event: String, command: String, owner: String?): HostEventHookTable.Change {
        val ctx = app ?: return HostEventHookTable.Change.Refused("host event hooks are not ready yet")
        val change = table().register(event, command, owner)
        if (change is HostEventHookTable.Change.Added && !persist(ctx, change.table)) {
            return HostEventHookTable.Change.Refused("could not save the hook")
        }
        return change
    }

    /** @return how many hooks were removed. */
    @Synchronized
    fun unregister(event: String, command: String?): Int {
        val ctx = app ?: return 0
        val (next, removed) = table().unregister(event, command)
        if (removed > 0) persist(ctx, next)
        return removed
    }

    /** Run every hook of [event] (the event line is already in the log). Never blocks the caller. */
    fun dispatch(event: String) {
        val hooks = table().forEvent(event)
        if (hooks.isEmpty()) return
        scope.launch {
            for (hook in hooks) {
                val line = GuestHookCommand.invocation(
                    hook.command,
                    mapOf("MINIS_EVENT" to event, "MINIS_HOOK" to "on-event"),
                )
                try {
                    AppLogger.info(TAG, "hook $event -> ${hook.command} (session=${hook.owner})")
                    val result = ExecutionCoordinator.execute(
                        sessionId = dispatchSessionId(hook.owner),
                        command = line,
                        timeout = HOOK_TIMEOUT_MS,
                        fsSessionId = hook.owner,
                    )
                    AppLogger.info(TAG, "hook $event exit=${result.exitCode}")
                } catch (t: Throwable) {
                    AppLogger.warning(TAG, "hook $event failed: ${t.message}")
                }
            }
        }
    }

    /**
     * The shell a host-started command runs in: its own, never the chat's
     * (a Stop in the chat must not reach it, and it must not queue behind the
     * agent's command), but mounted with the owning chat's `/var/minis` dirs.
     */
    fun dispatchSessionId(owner: String?): String =
        if (owner.isNullOrBlank()) "__host-hook__" else "__host-hook__-$owner"

    private fun persist(ctx: Context, table: HostEventHookTable): Boolean {
        val ok = ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putString(KEY, table.toJson().toString())
            .commit()
        if (!ok) AppLogger.warning(TAG, "failed to persist host event hooks")
        return ok
    }
}
