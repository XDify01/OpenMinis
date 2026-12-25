package com.openminis.app.notification

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** The token store behind minis-notify action buttons (pure parts). */
class SandboxNotifyActionsTest {

    @Test fun `tokens are random and recognisable`() {
        val a = SandboxNotifyActions.newToken()
        val b = SandboxNotifyActions.newToken()
        assertTrue(SandboxNotifyActions.isToken(a))
        assertTrue(a != b)
        assertFalse(SandboxNotifyActions.isToken("dyn:abc"))
        assertFalse(SandboxNotifyActions.isToken("act_../../x"))
    }

    @Test fun `entries round trip`() {
        val s = SandboxNotifyActions.Stored("/var/minis/shared/x.sh a", "chat-1", 99L)
        assertEquals(s, SandboxNotifyActions.decode(SandboxNotifyActions.encode(s)))
        val noSession = s.copy(session = null)
        assertEquals(noSession, SandboxNotifyActions.decode(SandboxNotifyActions.encode(noSession)))
    }

    @Test fun `a stored command that fails the check is not run`() {
        assertNull(SandboxNotifyActions.decode("""{"cmd":"/bin/sh -c id","session":null,"ts":1}"""))
        assertNull(SandboxNotifyActions.decode("not json"))
        assertNull(SandboxNotifyActions.decode(null))
    }

    @Test fun `oldest tokens go first when over the cap`() {
        val m = mapOf("c" to 3L, "a" to 1L, "b" to 2L, "d" to 4L)
        assertEquals(listOf("a", "b"), SandboxNotifyActions.tokensToDrop(m, keep = 2))
        assertTrue(SandboxNotifyActions.tokensToDrop(m, keep = 4).isEmpty())
        assertEquals(4, SandboxNotifyActions.tokensToDrop(m, keep = 0).size)
    }
}
