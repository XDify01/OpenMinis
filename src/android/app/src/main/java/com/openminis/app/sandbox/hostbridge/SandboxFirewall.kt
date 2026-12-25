// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.hostbridge

import android.content.Context
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import com.openminis.app.logging.AppLogger
import com.openminis.app.sandbox.ExecutionCoordinator
import com.openminis.app.sandbox.PRootKernel
import com.openminis.app.sandbox.RootfsManager
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import org.json.JSONArray
import org.json.JSONObject

/**
 * The sandbox network policy behind `minis-firewall` (see [FirewallPolicy]).
 * Persisted, and re-applied when the app starts ([sync]).
 *
 * `--strict` with wifi-only additionally binds the whole app process to
 * Wi-Fi with [ConnectivityManager.bindProcessToNetwork] - that includes the
 * model requests, so with no Wi-Fi the chat itself stops working until the
 * policy changes. It lasts until another policy is set or the app restarts.
 * Nothing here can drop the app's own traffic per uid; that needs root.
 */
object SandboxFirewall {

    private const val TAG = "SandboxFirewall"
    private const val PREFS = "sandbox_firewall"
    private const val KEY_POLICY = "policy"

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)

    @Volatile private var wifiCallback: ConnectivityManager.NetworkCallback? = null

    fun policy(context: Context): FirewallPolicy {
        val raw = context.applicationContext
            .getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .getString(KEY_POLICY, FirewallPolicy.ALLOW.wire)
        return FirewallPolicy.parse(raw) ?: FirewallPolicy.ALLOW
    }

    /** Store [policy], (re)start or stop the proxy and push the new proxy variables to live shells. */
    fun setPolicy(context: Context, policy: FirewallPolicy): Boolean {
        context.applicationContext
            .getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putString(KEY_POLICY, policy.wire)
            .apply()
        if (policy != FirewallPolicy.WIFI_ONLY) releaseStrict(context)
        return sync(context, policy)
    }

    /** Apply the stored (or given) policy. Returns false when the proxy could not start. */
    fun sync(context: Context, policy: FirewallPolicy = policy(context)): Boolean {
        val app = context.applicationContext
        val root = runCatching { RootfsManager.getInstance(app).rootfsDir }.getOrNull()
        val ok = if (policy.usesProxy) {
            SandboxHttpProxy.start(root, policy) { isOnWifi(app) }
        } else {
            SandboxHttpProxy.stop()
            true
        }
        if (PRootKernel.isBooted) {
            PRootKernel.updateProxy(app)
            scope.launch { runCatching { ExecutionCoordinator.broadcastProxyChange() } }
        }
        AppLogger.info(TAG, "policy=${policy.wire} proxy=${SandboxHttpProxy.isRunning()} ok=$ok")
        return ok
    }

    fun isOnWifi(context: Context): Boolean {
        val cm = context.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager ?: return false
        val caps = cm.activeNetwork?.let { cm.getNetworkCapabilities(it) } ?: return false
        return caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) ||
            caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)
    }

    fun snapshot(context: Context): JSONObject {
        val app = context.applicationContext
        val policy = policy(app)
        val cm = app.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
        val json = JSONObject()
            .put("policy", policy.wire)
            .put("proxy_running", SandboxHttpProxy.isRunning())
            .put("http_proxy", SandboxHttpProxy.envBlock()?.get("http_proxy") ?: JSONObject.NULL)
            .put("netlog", "/run/${SandboxHttpProxy.NETLOG_NAME}")
            .put("strict_bound", wifiCallback != null)
        if (policy.usesProxy && !SandboxHttpProxy.isRunning()) {
            json.put("warning", "proxy is not running (port ${SandboxHttpProxy.PORT} busy?), so the policy is not applied")
        }
        if (cm != null) {
            json.put("on_wifi", isOnWifi(app))
            json.put("restrict_background_status", restrictName(cm.restrictBackgroundStatus))
            json.put("active", networkJson(cm, cm.activeNetwork))
            val nets = JSONArray()
            @Suppress("DEPRECATION")
            for (n in cm.allNetworks) nets.put(networkJson(cm, n))
            json.put("networks", nets)
        }
        json.put(
            "note",
            "Applies to programs that honour http_proxy/https_proxy. Programs with their own sockets are not " +
                "affected (that would need root or a VpnService). A Settings > Network shell route overrides it.",
        )
        json.put("recent", SandboxHttpProxy.recentJson(8))
        return json
    }

    /** `set wifi-only --strict`: bind the app process to Wi-Fi while one is there. */
    @Synchronized
    fun applyStrict(context: Context): JSONObject {
        val app = context.applicationContext
        val cm = app.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
            ?: return JSONObject().put("error", "no_connectivity_manager")
        releaseStrict(app)
        val cb = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(network: Network) {
                cm.bindProcessToNetwork(network)
            }

            override fun onLost(network: Network) {
                if (cm.boundNetworkForProcess == network) cm.bindProcessToNetwork(null)
            }
        }
        val req = NetworkRequest.Builder()
            .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
            .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
            .build()
        cm.requestNetwork(req, cb)
        wifiCallback = cb
        return JSONObject()
            .put("applied", "wifi-only")
            .put("bound", cm.boundNetworkForProcess != null)
            .put("warning", "the whole app, model requests included, now uses Wi-Fi only until another policy is set or the app restarts")
    }

    @Synchronized
    fun releaseStrict(context: Context) {
        val cb = wifiCallback ?: return
        val cm = context.applicationContext.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
        runCatching { cm?.unregisterNetworkCallback(cb) }
        runCatching { cm?.bindProcessToNetwork(null) }
        wifiCallback = null
    }

    private fun networkJson(cm: ConnectivityManager, network: Network?): JSONObject {
        val json = JSONObject()
        if (network == null) return json.put("present", false)
        json.put("present", true)
        val nc = cm.getNetworkCapabilities(network) ?: return json.put("capabilities", JSONObject.NULL)
        json.put("wifi", nc.hasTransport(NetworkCapabilities.TRANSPORT_WIFI))
        json.put("cellular", nc.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR))
        json.put("vpn", nc.hasTransport(NetworkCapabilities.TRANSPORT_VPN))
        json.put("ethernet", nc.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET))
        json.put("internet", nc.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET))
        json.put("validated", nc.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED))
        json.put("not_metered", nc.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED))
        return json
    }

    private fun restrictName(status: Int): String = when (status) {
        ConnectivityManager.RESTRICT_BACKGROUND_STATUS_DISABLED -> "disabled"
        ConnectivityManager.RESTRICT_BACKGROUND_STATUS_WHITELISTED -> "whitelisted"
        ConnectivityManager.RESTRICT_BACKGROUND_STATUS_ENABLED -> "enabled"
        else -> "unknown"
    }
}
