package com.openminis.app.audio

import android.Manifest
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import android.os.SystemClock
import android.provider.Settings
import android.util.Log
import androidx.core.app.NotificationCompat
import androidx.core.content.ContextCompat
import com.openminis.app.R
import com.openminis.app.offload.OffloadPermissionManager
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch

/**
 * The microphone permission for sandbox apps. Android's RECORD_AUDIO is
 * asked for only when a guest app actually starts recording (the bridge's
 * microphone node starts running), through the same flow the agent's
 * offload commands use. Until it is granted the guest records silence.
 */
object AudioMic {
    private const val TAG = "AudioMic"
    private const val CHANNEL_ID = "minis_audio_mic"
    private const val NOTIFICATION_ID = 4412
    /** After a refusal, wait this long before asking again on the next recording. */
    private const val ASK_COOLDOWN_MS = 5 * 60 * 1000L

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    @Volatile private var asking = false
    @Volatile private var lastRefusalAt = 0L

    fun granted(context: Context): Boolean =
        ContextCompat.checkSelfPermission(context, Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED

    /** The guest started recording but the host has no permission. */
    fun onCaptureWanted(context: Context) {
        val app = context.applicationContext
        if (granted(app)) {
            AudioHost.setMicAllowed(true)
            return
        }
        if (!AudioSettingsStore.load(app).micEnabled) return
        val since = SystemClock.elapsedRealtime() - lastRefusalAt
        if (lastRefusalAt != 0L && since < ASK_COOLDOWN_MS) {
            Log.i(TAG, "microphone refused ${since / 1000} s ago; the guest records silence")
            return
        }
        request(app)
    }

    /** Ask now (also from `minis-audio mic` and the settings screen). Returns at once. */
    fun request(context: Context) {
        val app = context.applicationContext
        if (granted(app)) {
            AudioHost.setMicAllowed(true)
            return
        }
        if (asking) return
        asking = true
        scope.launch {
            try {
                var r = OffloadPermissionManager.requestAndroidPermission(listOf(Manifest.permission.RECORD_AUDIO))
                if (r != OffloadPermissionManager.AndroidPermissionResult.GRANTED &&
                    OffloadPermissionManager.pollForGrantRace({ granted(app) })
                ) {
                    r = OffloadPermissionManager.AndroidPermissionResult.GRANTED
                }
                if (r == OffloadPermissionManager.AndroidPermissionResult.GRANTED || granted(app)) {
                    lastRefusalAt = 0L
                    cancelNotice(app)
                    AudioHost.setMicAllowed(true)
                } else {
                    lastRefusalAt = SystemClock.elapsedRealtime()
                    AudioHost.setMicAllowed(false)
                    showNotice(app, timedOut = r == OffloadPermissionManager.AndroidPermissionResult.TIMEOUT)
                }
            } catch (t: Throwable) {
                Log.w(TAG, "permission request failed: ${t.message}")
            } finally {
                asking = false
            }
        }
    }

    /** Re-check after the user may have changed it in Android's settings. */
    fun refresh(context: Context) {
        if (granted(context.applicationContext)) {
            lastRefusalAt = 0L
            AudioHost.setMicAllowed(true)
        }
    }

    private fun showNotice(context: Context, timedOut: Boolean) {
        val nm = context.getSystemService(NotificationManager::class.java) ?: return
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && nm.getNotificationChannel(CHANNEL_ID) == null) {
            nm.createNotificationChannel(
                NotificationChannel(
                    CHANNEL_ID,
                    context.getString(R.string.audio_mic_channel),
                    NotificationManager.IMPORTANCE_DEFAULT,
                ),
            )
        }
        val settings = Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, Uri.fromParts("package", context.packageName, null))
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        val tap = PendingIntent.getActivity(context, 7, settings, PendingIntent.FLAG_IMMUTABLE)
        val n = NotificationCompat.Builder(context, CHANNEL_ID)
            .setSmallIcon(android.R.drawable.ic_btn_speak_now)
            .setContentTitle(context.getString(R.string.audio_mic_notice_title))
            .setContentText(
                context.getString(if (timedOut) R.string.audio_mic_notice_text_timeout else R.string.audio_mic_notice_text),
            )
            .setAutoCancel(true)
            .setContentIntent(tap)
            .build()
        try {
            nm.notify(NOTIFICATION_ID, n)
        } catch (e: SecurityException) {
            Log.w(TAG, "no notification permission: ${e.message}")
        }
    }

    private fun cancelNotice(context: Context) {
        context.getSystemService(NotificationManager::class.java)?.cancel(NOTIFICATION_ID)
    }
}
