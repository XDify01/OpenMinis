package com.openminis.app.sandbox

import com.openminis.app.ProductionSources
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.nio.file.Files

/**
 * The guest time zone follows the phone's (glibc reads /etc/localtime and
 * /usr/share/zoneinfo), and the Alpine-era fixed POSIX offset is only the
 * fallback for a zone the guest has no file for.
 */
class GuestTimezoneTest {

    @get:Rule
    val tmp = TemporaryFolder()

    // ── zone id → path ──────────────────────────────────────────────────

    @Test
    fun `plain IANA names map into zoneinfo`() {
        assertEquals("usr/share/zoneinfo/Asia/Jakarta", GuestTimezone.zoneInfoRelPath("Asia/Jakarta"))
        assertEquals(
            "usr/share/zoneinfo/America/Argentina/Buenos_Aires",
            GuestTimezone.zoneInfoRelPath("America/Argentina/Buenos_Aires"),
        )
        assertEquals("usr/share/zoneinfo/Etc/GMT+7", GuestTimezone.zoneInfoRelPath("Etc/GMT+7"))
        assertEquals("usr/share/zoneinfo/UTC", GuestTimezone.zoneInfoRelPath("UTC"))
        assertEquals("../usr/share/zoneinfo/Europe/Berlin", GuestTimezone.localtimeLinkTarget("Europe/Berlin"))
    }

    @Test
    fun `ids that could leave zoneinfo or are not names are refused`() {
        for (bad in listOf("", "../etc/passwd", "Asia/../../x", "/etc/passwd", "Asia//Jakarta", "Asia/", "GMT+07:00", "a b", "x".repeat(200))) {
            assertNull("'$bad'", GuestTimezone.zoneInfoRelPath(bad))
        }
    }

    // ── TZ value ────────────────────────────────────────────────────────

    @Test
    fun `TZ names the zone when the guest has its file, else the POSIX offset`() {
        assertEquals("Asia/Jakarta", GuestTimezone.tzValue("Asia/Jakarta", zoneFilePresent = true, posixFallback = "LCL-7"))
        assertEquals("LCL-7", GuestTimezone.tzValue("Asia/Jakarta", zoneFilePresent = false, posixFallback = "LCL-7"))
        // Android's "GMT+07:00" style custom ids have no zone file and are not names.
        assertEquals("LCL-7", GuestTimezone.tzValue("GMT+07:00", zoneFilePresent = true, posixFallback = "LCL-7"))
    }

    @Test
    fun `POSIX offsets invert the sign and keep minutes`() {
        val h = 3_600_000
        assertEquals("LCL-8", GuestTimezone.posixOffset(8 * h))
        assertEquals("LCL-5:30", GuestTimezone.posixOffset(5 * h + 30 * 60_000))
        assertEquals("LCL+3", GuestTimezone.posixOffset(-3 * h))
        assertEquals("LCL+3:30", GuestTimezone.posixOffset(-(3 * h + 30 * 60_000)))
        assertEquals("LCL+0", GuestTimezone.posixOffset(0))
        assertEquals("LCL-0:30", GuestTimezone.posixOffset(30 * 60_000))
        assertEquals("LCL+0:30", GuestTimezone.posixOffset(-30 * 60_000))
        assertEquals("LCL-5:45", GuestTimezone.posixOffset(5 * h + 45 * 60_000))
    }

    // ── /etc/localtime sync ─────────────────────────────────────────────

    private fun rootfsWith(vararg zones: String): File {
        val root = tmp.newFolder("rootfs")
        for (z in zones) File(root, "usr/share/zoneinfo/$z").apply { parentFile.mkdirs(); writeText("TZif-$z") }
        File(root, "etc").mkdirs()
        return root
    }

    @Test
    fun `localtime becomes a relative link to the zone and timezone names it`() {
        val root = rootfsWith("UTC", "Asia/Jakarta")
        Files.createSymbolicLink(File(root, "etc/localtime").toPath(), java.nio.file.Paths.get("../usr/share/zoneinfo/UTC"))

        val r = GuestTimezone.syncLocaltime(root, "Asia/Jakarta")

        assertTrue(r.zoneFilePresent)
        assertTrue(r.changed)
        val link = File(root, "etc/localtime").toPath()
        assertTrue(Files.isSymbolicLink(link))
        assertEquals("../usr/share/zoneinfo/Asia/Jakarta", Files.readSymbolicLink(link).toString())
        assertEquals("TZif-Asia/Jakarta", File(root, "etc/localtime").readText())
        assertEquals("Asia/Jakarta\n", File(root, "etc/timezone").readText())
    }

    @Test
    fun `a second sync to the same zone changes nothing`() {
        val root = rootfsWith("Europe/Berlin")
        assertTrue(GuestTimezone.syncLocaltime(root, "Europe/Berlin").changed)
        val again = GuestTimezone.syncLocaltime(root, "Europe/Berlin")
        assertTrue(again.zoneFilePresent)
        assertFalse(again.changed)
    }

    @Test
    fun `a regular localtime file is replaced too`() {
        val root = rootfsWith("America/New_York")
        File(root, "etc/localtime").writeText("old copy")
        GuestTimezone.syncLocaltime(root, "America/New_York")
        assertTrue(Files.isSymbolicLink(File(root, "etc/localtime").toPath()))
    }

    @Test
    fun `a missing zone file leaves localtime alone and reports it`() {
        val root = rootfsWith("UTC")
        Files.createSymbolicLink(File(root, "etc/localtime").toPath(), java.nio.file.Paths.get("../usr/share/zoneinfo/UTC"))

        val r = GuestTimezone.syncLocaltime(root, "Asia/Jakarta")

        assertFalse(r.zoneFilePresent)
        assertFalse(r.changed)
        assertEquals("../usr/share/zoneinfo/UTC", Files.readSymbolicLink(File(root, "etc/localtime").toPath()).toString())
        assertFalse(File(root, "etc/timezone").exists())
    }

    @Test
    fun `an unsafe id is never followed`() {
        val root = rootfsWith("UTC")
        File(root, "secret").writeText("x")
        val r = GuestTimezone.syncLocaltime(root, "../../secret")
        assertFalse(r.zoneFilePresent)
        assertFalse(File(root, "etc/localtime").exists())
    }

    // ── wiring (source drift guards) ────────────────────────────────────

    @Test
    fun `every spawn path takes TZ from currentGuestTz, none from the fixed offset`() {
        for (file in listOf("sandbox/FreshProcessShell.kt", "sandbox/PersistentShell.kt", "sandbox/TerminalSession.kt", "sandbox/ShellExecutor.kt")) {
            val src = ProductionSources.read(file)
            assertTrue("$file must call currentGuestTz()", src.contains("PRootKernel.currentGuestTz()"))
            assertFalse("$file must not use the fixed POSIX offset", src.contains("PRootKernel.posixTz()"))
        }
    }

    @Test
    fun `boot pins TMPDIR to the guest tmp and syncs the zone`() {
        val src = ProductionSources.read("sandbox/PRootKernel.kt")
        assertTrue(src.contains("customEnvironment[\"TMPDIR\"] = GUEST_TMPDIR"))
        assertTrue(src.contains("const val GUEST_TMPDIR = \"/tmp\""))
        assertTrue(src.contains("updateTimezone()"))
    }
}
