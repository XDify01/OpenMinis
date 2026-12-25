// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.hostbridge

/**
 * The guest commands the host may run on its own later: a `minis-notify`
 * action button the user taps, or a `minis-on-event` hook when an Android
 * event arrives. Both run without the agent in the loop, so what may be
 * stored is narrow on purpose:
 *
 *  - one program path plus plain word arguments, no shell syntax at all
 *    (no `;`, `|`, `&`, `$`, backquote, parentheses, redirection, quotes,
 *    newlines), so the stored text can only ever start that one program;
 *  - the program lives under `/var/minis/` (the user's own folders, e.g.
 *    `/var/minis/shared/hooks/x.sh`) or is a Minis CLI
 *    (`/usr/local/bin/minis-*`, `/usr/local/bin/android-*`);
 *  - a bare `minis-*` / `android-*` name is that CLI; any other relative
 *    path means the registering chat's workspace.
 *
 * Pure Kotlin (no Android types) so it is unit tested directly.
 */
object GuestHookCommand {

    const val MAX_CHARS = 240

    /** Shell metacharacters and quotes: never allowed. */
    private val META = Regex("[;|&`\$()<>\\n\\r\"'\\\\*?\\[\\]{}~#]")

    /** Words: path-ish characters, separated by single spaces after normalisation. */
    private val WORD = Regex("""[A-Za-z0-9._/+=:,@%\-]+""")

    private val MINIS_CLI = Regex("^(minis|android)-[a-z0-9-]+$")

    private val ALLOWED_PREFIXES = listOf("/var/minis/", "/usr/local/bin/minis-", "/usr/local/bin/android-")

    /**
     * The command as it will be stored and run, or null when it is refused.
     * Whitespace runs collapse to one space; a relative program path is
     * resolved against `/var/minis/workspace/`.
     */
    fun normalize(raw: String): String? {
        val t = raw.trim()
        if (t.isEmpty() || t.length > MAX_CHARS) return null
        if (META.containsMatchIn(t)) return null
        val parts = t.split(Regex("""\s+"""))
        if (parts.any { !WORD.matches(it) }) return null
        val program = parts[0]
        if (program.startsWith("-")) return null
        val abs = when {
            program.startsWith("/") -> program
            MINIS_CLI.matches(program) -> "/usr/local/bin/$program"
            else -> "/var/minis/workspace/$program"
        }
        if (abs.split('/').any { it == ".." }) return null
        if (ALLOWED_PREFIXES.none { abs.startsWith(it) }) return null
        // A CLI is a file directly in /usr/local/bin, not something below it.
        if (abs.startsWith("/usr/local/bin/") && abs.removePrefix("/usr/local/bin/").contains('/')) return null
        if (abs.endsWith("/")) return null
        return (listOf(abs) + parts.drop(1)).joinToString(" ")
    }

    fun isSafe(raw: String): Boolean = normalize(raw) != null

    /** Event names: lower-case words joined by `_`. */
    private val EVENT_NAME = Regex("^[a-z][a-z0-9_]{0,39}$")

    fun isEventName(name: String): Boolean = EVENT_NAME.matches(name)

    /**
     * The line the host hands the guest shell for an already-[normalize]d
     * [command]. Variables are host-built (names fixed, values checked) and
     * prefixed the POSIX way, so the hook can tell why it runs:
     * `MINIS_EVENT=battery_low MINIS_HOOK=on-event /var/minis/shared/hooks/x.sh`.
     */
    fun invocation(command: String, vars: Map<String, String>): String {
        val prefix = vars.entries
            .filter { (k, v) -> VAR_NAME.matches(k) && VAR_VALUE.matches(v) }
            .joinToString(" ") { (k, v) -> "$k=$v" }
        return if (prefix.isEmpty()) command else "$prefix $command"
    }

    private val VAR_NAME = Regex("^MINIS_[A-Z_]{1,30}$")
    private val VAR_VALUE = Regex("^[A-Za-z0-9._:-]{0,64}$")
}
