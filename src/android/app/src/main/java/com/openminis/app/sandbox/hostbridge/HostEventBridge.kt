// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox.hostbridge

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.net.ConnectivityManager
import android.net.Network
import android.os.BatteryManager
import android.os.PowerManager
import androidx.core.content.ContextCompat
import com.openminis.app.logging.AppLogger
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/**
 * Host -> sandbox event channel. Each Android event in [HostEvents] is
 * appended to `/run/android-events.jsonl` (one JSON object per line), runs
 * the `minis-on-event` hooks for it and refreshes the host status file.
 *
 * The receivers are registered at runtime (screen on/off and most others
 * cannot be declared in the manifest any more), so events are seen while
 * the app process is alive.
 */
object HostEventBridge {

    private const val TAG = "HostEventBridge"

    private val started = AtomicBoolean(false)
    private val lastBattery = AtomicInteger(-1)
    private val lastOnline = AtomicReference<Boolean?>(null)
    private val lastIdle = AtomicReference<Boolean?>(null)
    @Volatile private var inLowState = false
    @Volatile private var rootfsDir: File? = null
    @Volatile private var app: Context? = null
    private val logLock = Any()

    fun start(context: Context, rootfs: File) {
        val appCtx = context.applicationContext
        if (started.get()) {
            if (rootfsDir?.absolutePath == rootfs.absolutePath) return
            stop()
        }
        if (!started.compareAndSet(false, true)) return
        app = appCtx
        rootfsDir = rootfs
        lastBattery.set(-1)
        lastOnline.set(null)
        lastIdle.set(null)
        inLowState = false
        try {
            val sticky = ContextCompat.registerReceiver(
                appCtx, batteryReceiver, IntentFilter(Intent.ACTION_BATTERY_CHANGED), ContextCompat.RECEIVER_NOT_EXPORTED,
            )
            sticky?.let { onBattery(it, heartbeat = true) }
            ContextCompat.registerReceiver(
                appCtx,
                systemReceiver,
                IntentFilter().apply {
                    addAction(PowerManager.ACTION_DEVICE_IDLE_MODE_CHANGED)
                    addAction(Intent.ACTION_POWER_CONNECTED)
                    addAction(Intent.ACTION_POWER_DISCONNECTED)
                    addAction(Intent.ACTION_SCREEN_ON)
                    addAction(Intent.ACTION_SCREEN_OFF)
                },
                ContextCompat.RECEIVER_NOT_EXPORTED,
            )
            val pm = appCtx.getSystemService(Context.POWER_SERVICE) as? PowerManager
            lastIdle.set(pm?.isDeviceIdleMode)
            val cm = appCtx.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
            lastOnline.set(cm?.activeNetwork != null)
            cm?.registerDefaultNetworkCallback(networkCallback)
        } catch (t: Throwable) {
            AppLogger.warning(TAG, "start failed: ${t.message}")
        }
    }

    fun stop() {
        if (!started.compareAndSet(true, false)) return
        val ctx = app
        val cm = ctx?.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
        runCatching { ctx?.unregisterReceiver(batteryReceiver) }
        runCatching { ctx?.unregisterReceiver(systemReceiver) }
        runCatching { cm?.unregisterNetworkCallback(networkCallback) }
        app = null
        rootfsDir = null
    }

    /** Log [type], run its hooks, refresh the status file. */
    fun emit(type: String, extras: Map<String, Any?> = emptyMap()) {
        val root = rootfsDir ?: return
        val line = HostEvents.eventLine(System.currentTimeMillis(), type, extras)
        appendLine(File(root, "run"), line)
        HostEventHooks.dispatch(type)
        HostStatusPublisher.refresh()
    }

    private fun appendLine(runDir: File, line: String) {
        if (!runDir.parentFile.isDirectory) return
        synchronized(logLock) {
            try {
                runDir.mkdirs()
                val file = File(runDir, HostStatusFormat.EVENTS_FILE)
                HostEvents.trimLog(file.length(), { file.readLines() })?.let { file.writeText(it) }
                file.appendText(line + "\n")
            } catch (t: Throwable) {
                AppLogger.warning(TAG, "append failed: ${t.message}")
            }
        }
    }

    private val batteryReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            onBattery(intent, heartbeat = false)
        }
    }

    private fun onBattery(intent: Intent, heartbeat: Boolean) {
        val pct = HostStatusFormat.percent(
            intent.getIntExtra(BatteryManager.EXTRA_LEVEL, -1),
            intent.getIntExtra(BatteryManager.EXTRA_SCALE, 100),
        ) ?: return
        val prev = lastBattery.getAndSet(pct)
        if (heartbeat || prev < 0) {
            inLowState = pct <= HostEvents.BATTERY_LOW_PCT
            return
        }
        if (prev == pct) return
        val (nextLow, event) = HostEvents.batteryStep(inLowState, pct)
        inLowState = nextLow
        if (event != null) emit(event, mapOf("percent" to pct))
    }

    private val systemReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            when (intent.action) {
                PowerManager.ACTION_DEVICE_IDLE_MODE_CHANGED -> {
                    val pm = context.getSystemService(Context.POWER_SERVICE) as? PowerManager ?: return
                    val idle = pm.isDeviceIdleMode
                    HostEvents.edge(lastIdle.getAndSet(idle), idle, HostEvents.DOZE_ENTER, HostEvents.DOZE_EXIT)
                        ?.let { emit(it) }
                }
                Intent.ACTION_POWER_CONNECTED -> emit(HostEvents.POWER_CONNECTED)
                Intent.ACTION_POWER_DISCONNECTED -> emit(HostEvents.POWER_DISCONNECTED)
                Intent.ACTION_SCREEN_ON -> emit(HostEvents.SCREEN_ON)
                Intent.ACTION_SCREEN_OFF -> emit(HostEvents.SCREEN_OFF)
            }
        }
    }

    private val networkCallback = object : ConnectivityManager.NetworkCallback() {
        override fun onAvailable(network: Network) {
            HostEvents.edge(lastOnline.getAndSet(true), true, HostEvents.NETWORK_AVAILABLE, HostEvents.NETWORK_LOST)
                ?.let { emit(it) }
        }

        override fun onLost(network: Network) {
            // A default-network switch (Wi-Fi -> mobile) can report the old
            // network lost after the new one is already up: still online then.
            val cm = app?.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
            val active = cm?.activeNetwork
            if (active != null && active != network) return
            HostEvents.edge(lastOnline.getAndSet(false), false, HostEvents.NETWORK_AVAILABLE, HostEvents.NETWORK_LOST)
                ?.let { emit(it) }
        }
    }
}
