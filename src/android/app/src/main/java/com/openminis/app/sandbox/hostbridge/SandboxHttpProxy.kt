// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.hostbridge

import com.openminis.app.logging.AppLogger
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.io.InputStream
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.util.ArrayDeque
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import kotlin.concurrent.thread

/**
 * Loopback HTTP / CONNECT proxy behind `minis-firewall log|wifi-only|deny`.
 * The sandbox's proxy variables point at it while a policy other than
 * `allow` is set (see [envBlock] and PRootKernel.updateProxy). It logs
 * method + host:port of each request to `/run/minis-netlog.jsonl` (never
 * paths or headers) and refuses with 403 what [FirewallPolicy.refuses]
 * says. No root, no VpnService: the app's own HTTP clients (the model
 * requests) do not use it.
 */
object SandboxHttpProxy {

    const val PORT = 17890
    const val NETLOG_NAME = "minis-netlog.jsonl"
    private const val TAG = "SandboxHttpProxy"

    /** Idle read timeout on both ends of a tunnel, so an idle tunnel always unwinds. */
    private const val IDLE_TIMEOUT_MS = 20_000
    private const val MAX_RECENT = 200

    private val running = AtomicBoolean(false)
    private val recent = ArrayDeque<JSONObject>()
    private val logHits = AtomicInteger(0)
    private val logLock = Any()
    @Volatile private var server: ServerSocket? = null
    @Volatile private var logFile: File? = null
    @Volatile private var policy: FirewallPolicy = FirewallPolicy.ALLOW
    @Volatile private var onWifi: () -> Boolean = { true }

    fun isRunning(): Boolean = running.get()

    fun proxyUrl(): String = "http://127.0.0.1:$PORT"

    /** The proxy variables for the sandbox while the proxy runs, else null. */
    fun envBlock(): Map<String, String>? {
        if (!running.get()) return null
        val uri = proxyUrl()
        val noProxy = "localhost,127.0.0.1,::1"
        return linkedMapOf(
            "http_proxy" to uri,
            "https_proxy" to uri,
            "HTTP_PROXY" to uri,
            "HTTPS_PROXY" to uri,
            "no_proxy" to noProxy,
            "NO_PROXY" to noProxy,
        )
    }

    fun recentJson(limit: Int = 20): JSONArray {
        val arr = JSONArray()
        synchronized(recent) { recent.toList().takeLast(limit).forEach { arr.put(it) } }
        return arr
    }

    /**
     * Start (or re-point) the proxy for [newPolicy]. [rootfsDir] is where
     * `run/minis-netlog.jsonl` goes (null: memory only). Returns false when
     * the port could not be bound.
     */
    @Synchronized
    fun start(rootfsDir: File?, newPolicy: FirewallPolicy, wifiCheck: () -> Boolean): Boolean {
        policy = newPolicy
        onWifi = wifiCheck
        logFile = rootfsDir?.let { File(File(it, "run").also { d -> d.mkdirs() }, NETLOG_NAME) }
        if (running.get()) return true
        val ss = try {
            ServerSocket(PORT, 32, InetAddress.getByName("127.0.0.1"))
        } catch (t: Throwable) {
            AppLogger.warning(TAG, "proxy bind 127.0.0.1:$PORT failed: ${t.message}")
            return false
        }
        server = ss
        running.set(true)
        thread(name = "minis-http-proxy", isDaemon = true) {
            try {
                AppLogger.info(TAG, "listening 127.0.0.1:$PORT policy=${policy.wire}")
                while (running.get()) {
                    val client = try {
                        ss.accept()
                    } catch (_: Throwable) {
                        break
                    }
                    thread(name = "minis-proxy-conn", isDaemon = true) { handle(client) }
                }
            } finally {
                synchronized(this) {
                    if (server === ss) {
                        running.set(false)
                        runCatching { ss.close() }
                        server = null
                    }
                }
            }
        }
        return true
    }

    @Synchronized
    fun stop() {
        running.set(false)
        runCatching { server?.close() }
        server = null
        policy = FirewallPolicy.ALLOW
    }

    private fun handle(client: Socket) {
        try {
            client.soTimeout = IDLE_TIMEOUT_MS
            val header = readHeaders(client.getInputStream()) ?: return
            val head = HttpProxyWire.parseHead(header)
            if (head == null) {
                client.getOutputStream().write(HttpProxyWire.BAD_REQUEST.toByteArray())
                return
            }
            val connect = head.method == "CONNECT"
            val denied = FirewallPolicy.refuses(policy, runCatching { onWifi() }.getOrDefault(false))
            logHit(head.method, head.hostPort, denied)
            if (denied) {
                client.getOutputStream().write(HttpProxyWire.FORBIDDEN.toByteArray())
                return
            }
            val parsed = HttpProxyWire.parseHostPort(head.hostPort, defaultPort = if (connect) 443 else 80)
            if (parsed == null) {
                client.getOutputStream().write(HttpProxyWire.BAD_REQUEST.toByteArray())
                return
            }
            val remote = try {
                Socket(parsed.first, parsed.second)
            } catch (t: Throwable) {
                client.getOutputStream().write(HttpProxyWire.BAD_GATEWAY.toByteArray())
                return
            }
            remote.use {
                it.soTimeout = IDLE_TIMEOUT_MS
                if (connect) {
                    client.getOutputStream().write(HttpProxyWire.ESTABLISHED.toByteArray())
                } else {
                    // ISO-8859-1 maps the chars readHeaders made back to the exact bytes.
                    it.getOutputStream().write(HttpProxyWire.toOriginForm(header).toByteArray(Charsets.ISO_8859_1))
                }
                tunnel(client, it)
            }
        } catch (t: Throwable) {
            AppLogger.debug(TAG, "conn: ${t.message}")
        } finally {
            runCatching { client.close() }
        }
    }

    private fun readHeaders(input: InputStream): String? {
        val buf = StringBuilder()
        while (true) {
            val b = input.read()
            if (b < 0) return if (buf.isEmpty()) null else buf.toString()
            buf.append(b.toChar())
            if (b == '\n'.code && buf.endsWith("\r\n\r\n")) return buf.toString()
            if (buf.length > 16_384) return buf.toString()
        }
    }

    private fun tunnel(a: Socket, b: Socket) {
        val done = CountDownLatch(2)
        // When one side ends, half-close the other so the EOF reaches it (a
        // client reading to the end of a `Connection: close` reply sees it).
        fun pump(from: Socket, to: Socket) = thread(isDaemon = true) {
            try {
                from.getInputStream().copyTo(to.getOutputStream())
            } catch (_: Throwable) {
            } finally {
                runCatching { to.shutdownOutput() }
                done.countDown()
            }
        }
        pump(a, b)
        pump(b, a)
        // Bounded backstop: on expiry close both sockets so a blocked copy unwinds.
        if (!done.await(IDLE_TIMEOUT_MS + 5_000L, TimeUnit.MILLISECONDS)) {
            runCatching { a.close() }
            runCatching { b.close() }
            done.await(2_000L, TimeUnit.MILLISECONDS)
        }
    }

    private fun logHit(method: String, hostPort: String, denied: Boolean) {
        val obj = HttpProxyWire.netlogEntry(System.currentTimeMillis(), method, hostPort, denied, policy)
        synchronized(recent) {
            if (recent.size >= MAX_RECENT) recent.removeFirst()
            recent.addLast(obj)
        }
        val f = logFile ?: return
        try {
            synchronized(logLock) {
                if (logHits.incrementAndGet() % 256 == 0 && HttpProxyWire.shouldRotate(f.length())) {
                    val bak = File(f.parentFile, "$NETLOG_NAME.1")
                    bak.delete()
                    if (!f.renameTo(bak)) f.writeText("")
                }
                f.appendText(obj.toString() + "\n")
            }
        } catch (_: Throwable) {
        }
    }
}
