// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox

import java.io.File
import java.nio.file.Files
import java.nio.file.Paths
import kotlin.math.abs

/**
 * The guest's time zone, kept in step with the phone's.
 *
 * glibc (Arch Linux ARM) resolves local time from `/etc/localtime`, normally
 * a symlink to `/usr/share/zoneinfo/<Area>/<City>` from the `tzdata`
 * package, and from `TZ`, which it first tries as a zone file name under
 * /usr/share/zoneinfo. Either way the guest gets the zone's real rules, DST
 * included. The Alpine-era fixed POSIX offset (`LCL-7`) was a musl
 * workaround: it never changes at a DST transition and makes `date +%Z`
 * print `LCL`. It is now only the fallback for a zone the guest has no file
 * for.
 *
 * Everything here is plain JVM (no android.*), so it is unit-tested directly.
 */
object GuestTimezone {

    /** Rootfs-relative zoneinfo directory of Arch's tzdata. */
    const val ZONEINFO_DIR = "usr/share/zoneinfo"

    /** Rootfs-relative /etc/localtime. */
    const val LOCALTIME = "etc/localtime"

    /** Rootfs-relative /etc/timezone (Debian convention; tzlocal and some tools read it). */
    const val TIMEZONE_FILE = "etc/timezone"

    // IANA names: letters, digits, '_', '-', '+' in '/'-separated parts
    // (America/Argentina/Buenos_Aires, Etc/GMT+7, UTC). No '.', so no
    // "..", and no leading '/', so the path stays inside zoneinfo.
    private val ZONE_ID = Regex("[A-Za-z0-9_+-]+(/[A-Za-z0-9_+-]+)*")

    /**
     * The rootfs-relative zone file for [zoneId], or null when the id is not
     * a plain IANA-style name (empty, too long, or with characters that could
     * leave the zoneinfo directory).
     */
    fun zoneInfoRelPath(zoneId: String): String? {
        if (zoneId.isEmpty() || zoneId.length > 128 || !ZONE_ID.matches(zoneId)) return null
        return "$ZONEINFO_DIR/$zoneId"
    }

    /** Target of the /etc/localtime symlink, relative so it never leaves the rootfs on the host. */
    fun localtimeLinkTarget(zoneId: String): String = "../$ZONEINFO_DIR/$zoneId"

    /**
     * The `TZ` value for guest processes. With the zone file present it is
     * the zone name itself: glibc loads /usr/share/zoneinfo/<name> (DST
     * correct), and Python's zoneinfo, Node and Go understand the same name.
     * Without it, [posixFallback], a fixed offset that is at least right
     * until the next DST change.
     */
    fun tzValue(zoneId: String, zoneFilePresent: Boolean, posixFallback: String): String =
        if (zoneFilePresent && zoneInfoRelPath(zoneId) != null) zoneId else posixFallback

    /**
     * A POSIX TZ string for a fixed UTC offset. The name is always "LCL",
     * since an abbreviation such as "GMT+8" carries a sign of its own, and
     * the POSIX sign is the reverse of the UTC offset:
     * UTC+8 → "LCL-8", UTC+5:30 → "LCL-5:30", UTC-3 → "LCL+3".
     */
    fun posixOffset(offsetMs: Int): String {
        val secs = offsetMs / 1000L
        val hrs = abs(secs) / 3600
        val mins = (abs(secs) % 3600) / 60
        // Taken from the whole offset, so UTC+0:30 and UTC-0:30 differ too.
        val sign = if (secs > 0) "-" else "+"
        return if (mins != 0L) "LCL$sign$hrs:${"%02d".format(mins)}" else "LCL$sign$hrs"
    }

    /** What [syncLocaltime] found and did. */
    data class SyncResult(
        /** The guest has a zone file for the id; `TZ` may name the zone. */
        val zoneFilePresent: Boolean,
        /** /etc/localtime or /etc/timezone was rewritten. */
        val changed: Boolean,
    )

    /**
     * Point the guest's /etc/localtime at [zoneId] and write /etc/timezone.
     * Host-side file work only, no guest process. Leaves both files alone
     * when the zone id is not a plain name or the rootfs has no file for it
     * (tzdata removed, or a zone newer than the installed tzdata); the
     * caller then falls back to a POSIX `TZ`.
     *
     * The link is relative, like the ones the rootfs build writes, so
     * host-side code that reads it never follows it out of the rootfs. A
     * filesystem that refuses the symlink gets a copy of the zone file.
     */
    fun syncLocaltime(rootfsDir: File, zoneId: String): SyncResult {
        val rel = zoneInfoRelPath(zoneId) ?: return SyncResult(zoneFilePresent = false, changed = false)
        val zoneFile = File(rootfsDir, rel)
        if (!zoneFile.isFile) return SyncResult(zoneFilePresent = false, changed = false)

        var changed = false
        val localtime = File(rootfsDir, LOCALTIME)
        val path = localtime.toPath()
        val want = localtimeLinkTarget(zoneId)
        val current = if (Files.isSymbolicLink(path)) {
            runCatching { Files.readSymbolicLink(path).toString() }.getOrNull()
        } else {
            null
        }
        if (current != want) {
            localtime.parentFile?.mkdirs()
            if (Files.isSymbolicLink(path) || localtime.isFile) Files.deleteIfExists(path)
            if (!Files.exists(path, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                try {
                    Files.createSymbolicLink(path, Paths.get(want))
                } catch (_: Exception) {
                    zoneFile.copyTo(localtime, overwrite = true)
                }
                localtime.setReadable(true, false)
                changed = true
            }
        }

        val timezone = File(rootfsDir, TIMEZONE_FILE)
        val text = "$zoneId\n"
        if (Files.isSymbolicLink(timezone.toPath())) Files.deleteIfExists(timezone.toPath())
        if (!timezone.isFile || runCatching { timezone.readText() }.getOrNull() != text) {
            timezone.parentFile?.mkdirs()
            timezone.writeText(text)
            timezone.setReadable(true, false)
            changed = true
        }
        return SyncResult(zoneFilePresent = true, changed = changed)
    }
}
