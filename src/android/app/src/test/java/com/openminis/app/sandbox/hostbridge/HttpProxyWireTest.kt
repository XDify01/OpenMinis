package com.openminis.app.sandbox.hostbridge

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** minis-firewall: policies, the proxy's request parsing and the netlog format. */
class HttpProxyWireTest {

    @Test fun `policy words parse and a typo is not allow`() {
        assertEquals(FirewallPolicy.ALLOW, FirewallPolicy.parse("allow"))
        assertEquals(FirewallPolicy.LOG, FirewallPolicy.parse(" LOG "))
        assertEquals(FirewallPolicy.WIFI_ONLY, FirewallPolicy.parse("wifi"))
        assertEquals(FirewallPolicy.DENY, FirewallPolicy.parse("cut"))
        assertNull(FirewallPolicy.parse("alow"))
        assertNull(FirewallPolicy.parse(null))
    }

    @Test fun `what each policy refuses`() {
        assertFalse(FirewallPolicy.refuses(FirewallPolicy.ALLOW, onWifi = false))
        assertFalse(FirewallPolicy.refuses(FirewallPolicy.LOG, onWifi = false))
        assertFalse(FirewallPolicy.refuses(FirewallPolicy.WIFI_ONLY, onWifi = true))
        assertTrue(FirewallPolicy.refuses(FirewallPolicy.WIFI_ONLY, onWifi = false))
        assertTrue(FirewallPolicy.refuses(FirewallPolicy.DENY, onWifi = true))
        assertFalse(FirewallPolicy.ALLOW.usesProxy)
        assertTrue(FirewallPolicy.LOG.usesProxy)
    }

    @Test fun `request heads`() {
        val connect = HttpProxyWire.parseHead("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n")!!
        assertEquals(HttpProxyWire.RequestHead("CONNECT", "example.com:443", "example.com:443"), connect)
        val get = HttpProxyWire.parseHead("get http://a.test/x?token=1 HTTP/1.1\r\nhost: a.test:8080\r\n\r\n")!!
        assertEquals("GET", get.method)
        assertEquals("a.test:8080", get.hostPort)
        val noHost = HttpProxyWire.parseHead("GET http://b.test/ HTTP/1.0\r\n\r\n")!!
        assertEquals("http://b.test/", noHost.hostPort)
        assertNull(HttpProxyWire.parseHead("\r\n"))
        assertNull(HttpProxyWire.parseHead("GET\r\n\r\n"))
    }

    @Test fun `host and port forms`() {
        assertEquals("example.com" to 443, HttpProxyWire.parseHostPort("example.com:443", 80))
        assertEquals("example.com" to 80, HttpProxyWire.parseHostPort("example.com", 80))
        assertEquals("::1" to 443, HttpProxyWire.parseHostPort("[::1]:443", 80))
        assertEquals("2001:db8::1" to 80, HttpProxyWire.parseHostPort("[2001:db8::1]", 80))
        assertEquals("2001:db8::1" to 80, HttpProxyWire.parseHostPort("2001:db8::1", 80))
        assertEquals("::1" to 8080, HttpProxyWire.parseHostPort("http://[::1]:8080/x", 80))
        assertEquals("b.test" to 80, HttpProxyWire.parseHostPort("http://user:pw@b.test/p", 80))
        assertNull(HttpProxyWire.parseHostPort("", 80))
        assertNull(HttpProxyWire.parseHostPort("[::1", 80))
        assertNull(HttpProxyWire.parseHostPort("a:0", 80))
        assertNull(HttpProxyWire.parseHostPort("a:99999", 80))
        assertNull(HttpProxyWire.parseHostPort(":443", 80))
    }

    @Test fun `absolute-form requests reach the origin in origin form without Proxy headers`() {
        val head = "GET http://a.test:8080/p/q?x=1 HTTP/1.1\r\nHost: a.test:8080\r\nProxy-Connection: keep-alive\r\n" +
            "proxy-authorization: Basic x\r\nAccept: */*\r\n\r\n"
        assertEquals(
            "GET /p/q?x=1 HTTP/1.1\r\nHost: a.test:8080\r\nAccept: */*\r\n\r\n",
            HttpProxyWire.toOriginForm(head),
        )
        assertEquals("GET / HTTP/1.1\r\nHost: a\r\n\r\n", HttpProxyWire.toOriginForm("GET http://a HTTP/1.1\r\nHost: a\r\n\r\n"))
        val origin = "GET /x HTTP/1.1\r\nHost: a\r\n\r\n"
        assertEquals(origin, HttpProxyWire.toOriginForm(origin))
    }

    @Test fun `netlog entries carry host and decision, never a path`() {
        val e = HttpProxyWire.netlogEntry(5L, "GET", "a.test:80", denied = true, policy = FirewallPolicy.DENY)
        assertEquals(5L, e.getLong("ts"))
        assertEquals("GET", e.getString("method"))
        assertEquals("a.test:80", e.getString("host"))
        assertTrue(e.getBoolean("denied"))
        assertEquals("deny", e.getString("policy"))
        assertEquals(setOf("ts", "method", "host", "denied", "policy"), e.keySet())
        assertEquals(255, HttpProxyWire.netlogEntry(1, "GET", "h".repeat(400), false, FirewallPolicy.LOG).getString("host").length)
    }

    @Test fun `rotation threshold`() {
        assertFalse(HttpProxyWire.shouldRotate(5L * 1024 * 1024))
        assertTrue(HttpProxyWire.shouldRotate(5L * 1024 * 1024 + 1))
    }
}
