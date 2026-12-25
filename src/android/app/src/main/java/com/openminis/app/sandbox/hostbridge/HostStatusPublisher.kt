// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.hostbridge

import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.BatteryManager
import android.os.Environment
import android.os.StatFs
import com.openminis.app.MinisApp
import com.openminis.app.logging.AppLogger
import com.openminis.app.sandbox.NativeOffloadServer
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Writes the host status files into the rootfs' `/run`, so guest scripts can
 * `cat` / `jq` them without an offload round trip:
 *
 *  - `/run/minis-host-status.json`  battery, charging, temperature, storage,
 *    foreground, offload state, firewall, Doze ([HostStatusFormat]);
 *  - `/run/minis-proc.json`         the readable /proc ([ProcfsSnapshot]);
 *  - `/run/android-events.jsonl`    the event feed ([HostEventBridge]);
 *  - `/run/minis-netlog.jsonl`      the firewall proxy's log ([SandboxHttpProxy]).
 *
 * Refreshed on every bridged event and on a [INTERVAL_MS] heartbeat while the
 * process runs. Each file is written to a temp name and renamed, so a reader
 * never sees half a file.
 */
object HostStatusPublisher {

    private const val TAG = "HostStatusPublisher"
    private const val INTERVAL_MS = 60_000L

    private val started = AtomicBoolean(false)
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private var job: Job? = null
    @Volatile private var rootfs: File? = null
    @Volatile private var app: Context? = null

    /** Everything the host bridge needs at app start: hooks, firewall, event receivers, heartbeat. Idempotent. */
    fun start(context: Context, rootfsDir: File) {
        val appCtx = context.applicationContext
        app = appCtx
        rootfs = rootfsDir
        HostEventHooks.init(appCtx)
        runCatching { SandboxFirewall.sync(appCtx) }
            .onFailure { AppLogger.warning(TAG, "firewall sync failed: ${it.message}") }
        HostEventBridge.start(appCtx, rootfsDir)
        scope.launch { writeOnce(appCtx, rootfsDir) }
        if (!started.compareAndSet(false, true)) return
        job = scope.launch {
            while (isActive) {
                delay(INTERVAL_MS)
                val r = rootfs ?: continue
                writeOnce(appCtx, r)
            }
        }
    }

    /** Refresh now, e.g. once the rootfs exists after the first boot. */
    fun refresh() {
        val ctx = app ?: return
        val r = rootfs ?: return
        scope.launch { writeOnce(ctx, r) }
    }

    /** Before the rootfs is deleted (reset): stop writing into it. [start] again once it is back. */
    @Synchronized
    fun stop() {
        job?.cancel()
        job = null
        started.set(false)
        rootfs = null
        HostEventBridge.stop()
    }

    @Synchronized
    fun writeOnce(context: Context, rootfsDir: File) {
        // After stop() (a reset deleting the tree) nothing may recreate /run in it.
        if (rootfs?.absolutePath != rootfsDir.absolutePath || !rootfsDir.isDirectory) return
        try {
            val runDir = File(rootfsDir, "run").also { it.mkdirs() }
            val proc = ProcfsSnapshotAndroid.snapshot()
            writeAtomically(File(runDir, HostStatusFormat.STATUS_FILE), HostStatusFormat.toJson(status(context, proc)).toString())
            writeAtomically(File(runDir, HostStatusFormat.PROC_FILE), proc.toString())
        } catch (t: Throwable) {
            AppLogger.warning(TAG, "write failed: ${t.message}")
        }
    }

    private fun writeAtomically(target: File, text: String) {
        val tmp = File(target.parentFile, target.name + ".tmp")
        tmp.writeText(text)
        if (!tmp.renameTo(target)) {
            target.writeText(text)
            tmp.delete()
        }
    }

    private fun status(context: Context, proc: org.json.JSONObject): HostStatusFormat.Status {
        val app = context.applicationContext
        val battery = app.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))?.let { b ->
            val status = b.getIntExtra(BatteryManager.EXTRA_STATUS, -1)
            val tenths = b.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, Int.MIN_VALUE)
            HostStatusFormat.Battery(
                percent = HostStatusFormat.percent(
                    b.getIntExtra(BatteryManager.EXTRA_LEVEL, -1),
                    b.getIntExtra(BatteryManager.EXTRA_SCALE, 100),
                ),
                charging = if (status < 0) null else
                    status == BatteryManager.BATTERY_STATUS_CHARGING || status == BatteryManager.BATTERY_STATUS_FULL,
                plugged = HostStatusFormat.pluggedName(b.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0)),
                temperatureTenths = tenths.takeIf { it != Int.MIN_VALUE },
            )
        }
        var free: Long? = null
        var total: Long? = null
        var storageError: String? = null
        try {
            val s = StatFs(Environment.getDataDirectory().path)
            free = s.availableBytes
            total = s.totalBytes
        } catch (t: Throwable) {
            storageError = t.message ?: "StatFs unavailable"
        }
        return HostStatusFormat.Status(
            timestampMs = System.currentTimeMillis(),
            appForeground = (app as? MinisApp)?.isAppForeground() == true,
            offloadHandlers = NativeOffloadServer.registeredHandlers.toList(),
            offloadListening = NativeOffloadServer.isListening,
            battery = battery,
            storageFreeBytes = free,
            storageTotalBytes = total,
            storageError = storageError,
            httpProxy = SandboxHttpProxy.envBlock()?.get("http_proxy"),
            firewallPolicy = SandboxFirewall.policy(app).wire,
            firewallProxyRunning = SandboxHttpProxy.isRunning(),
            doze = runCatching { DozeSnapshot.json(app) }.getOrNull(),
            proc = proc,
            hooks = HostEventHooks.table().size,
        )
    }
}
