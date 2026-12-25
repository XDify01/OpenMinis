// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.hostbridge

import org.json.JSONObject

/**
 * `minis-firewall` policies. All of them work without root: they act through
 * the loopback proxy [SandboxHttpProxy] that the sandbox's `http_proxy` /
 * `https_proxy` point at, so they reach programs that honour those
 * variables (curl, wget, pip, npm, git over https, pacman, ...). A program
 * that opens its own sockets is not affected; real per-app blocking would
 * need root (iptables) or a VpnService, which this does not use.
 *
 *  - allow: no proxy, the sandbox connects as before;
 *  - log: proxy on, every request logged to /run/minis-netlog.jsonl, nothing refused;
 *  - wifi-only: proxy on and logging, requests refused (403) while the active network is not Wi-Fi;
 *  - deny: proxy on and logging, every request refused (403).
 */
enum class FirewallPolicy(val wire: String) {
    ALLOW("allow"),
    LOG("log"),
    WIFI_ONLY("wifi-only"),
    DENY("deny");

    val usesProxy: Boolean get() = this != ALLOW

    companion object {
        /** Null for an unknown word, so a typo never silently means "allow". */
        fun parse(raw: String?): FirewallPolicy? = when (raw?.trim()?.lowercase()) {
            "allow", "on", "open" -> ALLOW
            "log", "audit" -> LOG
            "wifi-only", "wifi", "wlan" -> WIFI_ONLY
            "deny", "block", "off", "cut" -> DENY
            else -> null
        }

        /** Whether the proxy refuses a request under [policy]. */
        fun refuses(policy: FirewallPolicy, onWifi: Boolean): Boolean = when (policy) {
            ALLOW, LOG -> false
            WIFI_ONLY -> !onWifi
            DENY -> true
        }
    }
}

/** Request parsing and the netlog line format of [SandboxHttpProxy]; no I/O, unit tested. */
object HttpProxyWire {

    data class RequestHead(val method: String, val target: String, val hostPort: String)

    /**
     * Method, request target and the authority to connect to from an HTTP
     * request head: CONNECT's target, else the Host header, else the target.
     */
    fun parseHead(header: String): RequestHead? {
        val first = header.lineSequence().firstOrNull()?.trim().orEmpty()
        val parts = first.split(' ')
        val method = parts.getOrNull(0).orEmpty()
        val target = parts.getOrNull(1).orEmpty()
        if (method.isEmpty() || target.isEmpty()) return null
        val hostPort = if (method.equals("CONNECT", true)) {
            target
        } else {
            header.lineSequence().drop(1)
                .firstOrNull { it.startsWith("Host:", true) }
                ?.substringAfter(':')?.trim()?.ifBlank { null }
                ?: target
        }
        return RequestHead(method.uppercase(), target, hostPort)
    }

    /**
     * Split an authority into (host, port). Accepts "example.com:443",
     * "[::1]:443", a bare host, and an absolute-form target
     * ("http://[::1]:8080/x"). A bracketed IPv6 literal loses its brackets;
     * an unbracketed multi-colon authority is a bare IPv6 host. Null when
     * nothing sensible can be parsed.
     */
    fun parseHostPort(raw: String, defaultPort: Int): Pair<String, Int>? {
        var s = raw.trim()
        if (s.isEmpty()) return null
        val scheme = s.indexOf("://")
        if (scheme >= 0) {
            s = s.substring(scheme + 3)
            val slash = s.indexOf('/')
            if (slash >= 0) s = s.substring(0, slash)
        }
        s = s.substringAfterLast('@')
        if (s.isEmpty()) return null
        if (s.startsWith("[")) {
            val close = s.indexOf(']')
            if (close < 0) return null
            val host = s.substring(1, close)
            if (host.isEmpty()) return null
            val port = if (s.length > close + 1 && s[close + 1] == ':') {
                s.substring(close + 2).toIntOrNull() ?: return null
            } else {
                defaultPort
            }
            if (port !in 1..65535) return null
            return host to port
        }
        val first = s.indexOf(':')
        if (first < 0) return s to defaultPort
        if (s.indexOf(':', first + 1) >= 0) return s to defaultPort
        val host = s.substring(0, first)
        val port = s.substring(first + 1).toIntOrNull() ?: return null
        if (host.isEmpty() || port !in 1..65535) return null
        return host to port
    }

    /**
     * The request head as the origin server should see it: an absolute-form
     * target ("GET http://h/p HTTP/1.1") becomes origin-form ("GET /p
     * HTTP/1.1") and the hop-by-hop `Proxy-*` headers are dropped. The head
     * is the ISO-8859-1 text read off the socket, so bytes survive as-is.
     */
    fun toOriginForm(header: String): String {
        val lines = header.split("\r\n")
        val first = lines.firstOrNull() ?: return header
        val parts = first.split(' ')
        val rewritten = if (parts.size >= 3 && parts[1].contains("://")) {
            val afterScheme = parts[1].substringAfter("://")
            val slash = afterScheme.indexOf('/')
            val path = if (slash >= 0) afterScheme.substring(slash) else "/"
            (listOf(parts[0], path) + parts.drop(2)).joinToString(" ")
        } else {
            first
        }
        val rest = lines.drop(1).filterNot { it.startsWith("Proxy-", ignoreCase = true) }
        return (listOf(rewritten) + rest).joinToString("\r\n")
    }

    /**
     * One netlog entry. Only method, host:port, the decision and the policy:
     * never the path or query (they can carry tokens), never headers.
     */
    fun netlogEntry(ts: Long, method: String, hostPort: String, denied: Boolean, policy: FirewallPolicy): JSONObject =
        JSONObject()
            .put("ts", ts)
            .put("method", method)
            .put("host", hostPort.take(255))
            .put("denied", denied)
            .put("policy", policy.wire)

    /** Rotate the netlog to `.1` when it has grown past [maxBytes]. */
    fun shouldRotate(sizeBytes: Long, maxBytes: Long = 5L * 1024 * 1024): Boolean = sizeBytes > maxBytes

    const val FORBIDDEN = "HTTP/1.1 403 Forbidden\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n" +
        "Blocked by minis-firewall (see minis-firewall status).\n"
    const val BAD_REQUEST = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n"
    const val BAD_GATEWAY = "HTTP/1.1 502 Bad Gateway\r\nConnection: close\r\n\r\n"
    const val ESTABLISHED = "HTTP/1.1 200 Connection Established\r\n\r\n"
}
