// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.hostbridge

import org.json.JSONArray
import org.json.JSONObject

/**
 * The `minis-on-event` registrations: event name -> hooks, in the order
 * they were added. Immutable; every change returns a new table, which
 * [HostEventHooks] persists. No Android types, so the bookkeeping is unit
 * tested directly.
 *
 * Each hook remembers the chat that registered it ([Hook.owner]) so it runs
 * with that chat's `/var/minis/workspace`, like the command the agent typed.
 */
data class HostEventHookTable(val hooks: Map<String, List<Hook>> = emptyMap()) {

    data class Hook(val command: String, val owner: String?)

    sealed class Change {
        data class Added(val table: HostEventHookTable, val hook: Hook) : Change()
        data class AlreadyThere(val hook: Hook) : Change()
        data class Refused(val reason: String) : Change()
    }

    fun forEvent(event: String): List<Hook> = hooks[event].orEmpty()

    val size: Int get() = hooks.values.sumOf { it.size }

    fun register(event: String, command: String, owner: String?): Change {
        val ev = event.trim()
        if (ev !in HostEvents.ALL) {
            return Change.Refused("unknown event '$ev' (known: ${HostEvents.ALL.joinToString(" ")})")
        }
        val cmd = GuestHookCommand.normalize(command)
            ?: return Change.Refused(
                "command refused: one program under /var/minis/ (or a minis-* / android-* CLI) " +
                    "plus plain words, no shell syntax or quotes, at most ${GuestHookCommand.MAX_CHARS} characters",
            )
        val cur = forEvent(ev)
        cur.firstOrNull { it.command == cmd }?.let { return Change.AlreadyThere(it) }
        if (cur.size >= MAX_PER_EVENT) return Change.Refused("event '$ev' already has $MAX_PER_EVENT hooks")
        if (size >= MAX_TOTAL) return Change.Refused("already $MAX_TOTAL hooks in total")
        val hook = Hook(cmd, owner?.takeIf { it.isNotBlank() })
        return Change.Added(copy(hooks = hooks + (ev to cur + hook)), hook)
    }

    /**
     * Drop [command] (normalised the same way it was stored) from [event], or
     * every hook of [event] when [command] is null/blank. Returns the new
     * table and how many hooks went.
     */
    fun unregister(event: String, command: String?): Pair<HostEventHookTable, Int> {
        val ev = event.trim()
        val cur = forEvent(ev)
        if (command.isNullOrBlank()) {
            return copy(hooks = hooks - ev) to cur.size
        }
        val cmd = GuestHookCommand.normalize(command) ?: command.trim()
        val next = cur.filterNot { it.command == cmd }
        val removed = cur.size - next.size
        val map = if (next.isEmpty()) hooks - ev else hooks + (ev to next)
        return copy(hooks = map) to removed
    }

    fun toJson(): JSONObject {
        val obj = JSONObject()
        for ((event, list) in hooks.toSortedMap()) {
            val arr = JSONArray()
            for (h in list) {
                arr.put(JSONObject().put("command", h.command).put("session", h.owner ?: JSONObject.NULL))
            }
            obj.put(event, arr)
        }
        return obj
    }

    companion object {
        const val MAX_PER_EVENT = 8
        const val MAX_TOTAL = 32

        /**
         * Reads what [toJson] wrote. Entries that no longer pass the command
         * check or name an unknown event are dropped, so a stored table can
         * never widen what runs. A bare string entry (the OpenMinis-Linux
         * format) is accepted with no owner.
         */
        fun fromJson(raw: String?): HostEventHookTable {
            if (raw.isNullOrBlank()) return HostEventHookTable()
            val obj = runCatching { JSONObject(raw) }.getOrNull() ?: return HostEventHookTable()
            val out = linkedMapOf<String, List<Hook>>()
            for (event in obj.keys().asSequence().sorted()) {
                if (event !in HostEvents.ALL) continue
                val arr = obj.optJSONArray(event) ?: continue
                val list = mutableListOf<Hook>()
                for (i in 0 until arr.length()) {
                    val item = arr.opt(i)
                    val (cmdRaw, owner) = when (item) {
                        is JSONObject -> item.optString("command") to
                            (if (item.isNull("session")) null else item.optString("session").ifBlank { null })
                        is String -> item to null
                        else -> continue
                    }
                    val cmd = GuestHookCommand.normalize(cmdRaw) ?: continue
                    if (list.none { it.command == cmd }) list += Hook(cmd, owner)
                }
                if (list.isNotEmpty()) out[event] = list.take(MAX_PER_EVENT)
            }
            return HostEventHookTable(out)
        }
    }
}

/** The Android events the bridge reports, as they appear in `/run/android-events.jsonl`. */
object HostEvents {
    const val BATTERY_LOW = "battery_low"
    const val BATTERY_OK = "battery_ok"
    const val POWER_CONNECTED = "power_connected"
    const val POWER_DISCONNECTED = "power_disconnected"
    const val SCREEN_ON = "screen_on"
    const val SCREEN_OFF = "screen_off"
    const val DOZE_ENTER = "doze_enter"
    const val DOZE_EXIT = "doze_exit"
    const val NETWORK_AVAILABLE = "network_available"
    const val NETWORK_LOST = "network_lost"

    val ALL: List<String> = listOf(
        BATTERY_LOW, BATTERY_OK, POWER_CONNECTED, POWER_DISCONNECTED, SCREEN_ON, SCREEN_OFF,
        DOZE_ENTER, DOZE_EXIT, NETWORK_AVAILABLE, NETWORK_LOST,
    )

    /** Battery hysteresis: enter low at <= 15 %, leave at >= 20 %. */
    const val BATTERY_LOW_PCT = 15
    const val BATTERY_OK_PCT = 20

    /**
     * One battery reading. Returns the new low state and the event to emit,
     * if any. Oscillating between 15 and 20 must not fire again.
     */
    fun batteryStep(inLow: Boolean, pct: Int): Pair<Boolean, String?> {
        if (!inLow && pct <= BATTERY_LOW_PCT) return true to BATTERY_LOW
        if (inLow && pct >= BATTERY_OK_PCT) return false to BATTERY_OK
        return inLow to null
    }

    /** A transition of a boolean state: the event for [now], or null on the first reading or no change. */
    fun edge(prev: Boolean?, now: Boolean, onTrue: String, onFalse: String): String? =
        if (prev == null || prev == now) null else if (now) onTrue else onFalse

    /** One line of `/run/android-events.jsonl`. */
    fun eventLine(ts: Long, type: String, extras: Map<String, Any?> = emptyMap()): String {
        val obj = JSONObject().put("ts", ts).put("type", type)
        for ((k, v) in extras) if (k != "ts" && k != "type") obj.put(k, v ?: JSONObject.NULL)
        return obj.toString()
    }

    /**
     * Event log rotation: past [maxBytes] keep the last [keepLines] lines.
     * Returns the text to write back, or null to leave the file as it is.
     */
    fun trimLog(currentBytes: Long, lines: () -> List<String>, maxBytes: Long = 256 * 1024, keepLines: Int = 200): String? {
        if (currentBytes <= maxBytes) return null
        val keep = lines().filter { it.isNotBlank() }.takeLast(keepLines)
        return if (keep.isEmpty()) "" else keep.joinToString("\n", postfix = "\n")
    }
}
