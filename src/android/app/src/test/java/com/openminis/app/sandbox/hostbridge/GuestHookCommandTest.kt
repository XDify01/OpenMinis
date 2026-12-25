package com.openminis.app.sandbox.hostbridge

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** What `minis-notify` buttons and `minis-on-event` hooks may store and run. */
class GuestHookCommandTest {

    @Test fun `a script under var-minis with plain arguments passes unchanged`() {
        assertEquals("/var/minis/shared/hooks/x.sh a b=c", GuestHookCommand.normalize("/var/minis/shared/hooks/x.sh a b=c"))
    }

    @Test fun `whitespace runs collapse`() {
        assertEquals("/var/minis/shared/x.sh a b", GuestHookCommand.normalize("  /var/minis/shared/x.sh \t a   b "))
    }

    @Test fun `a relative path means the chat workspace`() {
        assertEquals("/var/minis/workspace/hooks/x.sh", GuestHookCommand.normalize("hooks/x.sh"))
    }

    @Test fun `a bare minis or android CLI name is that CLI`() {
        assertEquals("/usr/local/bin/minis-toast hi", GuestHookCommand.normalize("minis-toast hi"))
        assertEquals("/usr/local/bin/android-open https://example.com/a", GuestHookCommand.normalize("android-open https://example.com/a"))
        assertEquals("/usr/local/bin/minis-notify --title x", GuestHookCommand.normalize("/usr/local/bin/minis-notify --title x"))
    }

    @Test fun `shell syntax is refused`() {
        for (bad in listOf(
            "/var/minis/x.sh; rm -rf /", "/var/minis/x.sh | sh", "/var/minis/x.sh && y", "/var/minis/x.sh `id`",
            "/var/minis/x.sh \$(id)", "/var/minis/x.sh > /etc/passwd", "/var/minis/x.sh < f", "/var/minis/x.sh \"a b\"",
            "/var/minis/x.sh 'a'", "/var/minis/x.sh\nid", "/var/minis/x.sh *", "/var/minis/x.sh ~", "/var/minis/x.sh a\\b",
            "/var/minis/x.sh \$HOME", "/var/minis/x.sh #c", "/var/minis/x.sh {a,b}",
        )) {
            assertNull(bad, GuestHookCommand.normalize(bad))
        }
    }

    @Test fun `programs outside the allowed places are refused`() {
        assertNull(GuestHookCommand.normalize("/bin/sh -c id"))
        assertNull(GuestHookCommand.normalize("/usr/bin/curl x"))
        assertNull(GuestHookCommand.normalize("/usr/local/bin/other"))
        assertEquals("a bare word is a file in the workspace, not /bin/sh", "/var/minis/workspace/sh", GuestHookCommand.normalize("sh"))
        assertFalse(GuestHookCommand.isSafe("/var/minisX/x.sh"))
    }

    @Test fun `dot-dot cannot climb out`() {
        assertNull(GuestHookCommand.normalize("/var/minis/../../bin/sh"))
        assertNull(GuestHookCommand.normalize("../../bin/sh"))
        assertNull(GuestHookCommand.normalize("/usr/local/bin/minis-x/../../../bin/sh"))
        assertNull("only files directly in /usr/local/bin", GuestHookCommand.normalize("/usr/local/bin/minis-x/y"))
    }

    @Test fun `empty, option-like, directory and overlong commands are refused`() {
        assertNull(GuestHookCommand.normalize(""))
        assertNull(GuestHookCommand.normalize("   "))
        assertNull(GuestHookCommand.normalize("-x"))
        assertNull(GuestHookCommand.normalize("/var/minis/shared/"))
        assertNull(GuestHookCommand.normalize("/var/minis/" + "a".repeat(GuestHookCommand.MAX_CHARS)))
        assertTrue(GuestHookCommand.isSafe("/var/minis/" + "a".repeat(GuestHookCommand.MAX_CHARS - 11)))
    }

    @Test fun `event names are lower-case words`() {
        assertTrue(GuestHookCommand.isEventName("battery_low"))
        assertFalse(GuestHookCommand.isEventName("Battery"))
        assertFalse(GuestHookCommand.isEventName("a b"))
        assertFalse(GuestHookCommand.isEventName(""))
    }

    @Test fun `invocation prefixes only well-formed MINIS variables`() {
        val line = GuestHookCommand.invocation(
            "/var/minis/x.sh",
            linkedMapOf("MINIS_EVENT" to "screen_on", "MINIS_HOOK" to "on-event", "PATH" to "/evil", "MINIS_X" to "a b"),
        )
        assertEquals("MINIS_EVENT=screen_on MINIS_HOOK=on-event /var/minis/x.sh", line)
        assertEquals("/var/minis/x.sh", GuestHookCommand.invocation("/var/minis/x.sh", emptyMap()))
    }
}
