// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.offload

/**
 * Argument shapes shared by the host bridge CLIs (minis-toast, minis-notify,
 * minis-on-event, ...). No Android types, so they are unit tested.
 */
internal object HostBridgeArgs {

    /**
     * argv (without the program name) split at the first `--`: the part the
     * option parser reads, and the raw rest (null when there is no `--`).
     * Lets a hook command carry its own `-x` options:
     * `minis-on-event register screen_on -- /var/minis/shared/hooks/x.sh -v`.
     */
    fun splitAtDoubleDash(args: List<String>): Pair<List<String>, List<String>?> {
        val i = args.indexOf("--")
        return if (i < 0) args to null else args.subList(0, i) to args.subList(i + 1, args.size)
    }

    data class NotifyAction(val label: String, val command: String)

    /** Up to three action buttons, as Android shows. */
    const val MAX_ACTIONS = 3

    /** The option names of button [n] (1-based): `--action-label` / `--action-command`, then `-2`, `-3`. */
    fun actionKeys(n: Int): Pair<String, String> =
        if (n == 1) "action-label" to "action-command" else "action-label-$n" to "action-command-$n"

    /**
     * The action buttons from `--action-label[-N]` / `--action-command[-N]`.
     * Left: the error message. A label without a command (or the reverse) is
     * an error; so is a label longer than Android shows usefully.
     */
    fun notifyActions(get: (String) -> String?): Either<String, List<NotifyAction>> {
        val out = mutableListOf<NotifyAction>()
        for (n in 1..MAX_ACTIONS) {
            val (lk, ck) = actionKeys(n)
            val label = get(lk)?.trim()
            val cmd = get(ck)?.trim()
            if (label.isNullOrEmpty() && cmd.isNullOrEmpty()) continue
            if (label.isNullOrEmpty() || cmd.isNullOrEmpty()) {
                return Either.Left("--$lk and --$ck go together")
            }
            if (label.length > MAX_LABEL) return Either.Left("--$lk is longer than $MAX_LABEL characters")
            out += NotifyAction(label, cmd)
        }
        return Either.Right(out)
    }

    const val MAX_LABEL = 30

    /**
     * `register <event> <command...>` and `unregister <event> (command...)`,
     * where unregister's command is optional:
     * the command is the raw part after `--`, else the positionals after the
     * event, else `--command`. Null when none was given.
     */
    fun hookCommand(positional: List<String>, afterDashes: List<String>?, commandOption: String?): String? {
        afterDashes?.takeIf { it.isNotEmpty() }?.let { return it.joinToString(" ") }
        val words = positional.drop(2)
        if (words.isNotEmpty()) return words.joinToString(" ")
        return commandOption?.takeIf { it.isNotBlank() }
    }

    /** Toast text: positionals, else `--text`. */
    fun toastText(positional: List<String>, textOption: String?): String? =
        positional.joinToString(" ").ifBlank { null } ?: textOption?.takeIf { it.isNotBlank() }

    sealed class Either<out L, out R> {
        data class Left<L>(val value: L) : Either<L, Nothing>()
        data class Right<R>(val value: R) : Either<Nothing, R>()
    }
}
