package com.openminis.app.audio

import android.Manifest
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.util.Log
import androidx.core.app.NotificationCompat
import androidx.core.app.ServiceCompat
import androidx.core.content.ContextCompat
import com.openminis.app.R

/**
 * Keeps the app process (and with it the sandbox) alive while a Linux app
 * plays sound or records, so music keeps playing with the screen off.
 * Started on the first sound, stopped 20 s after the last. While recording
 * it also carries the microphone type, which Android 11+ needs to keep the
 * microphone open in the background (it must be started while the app is
 * on screen; otherwise Android records silence until the app is visible).
 */
class AudioForegroundService : Service() {

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP_SERVER) {
            AudioSession.stop(applicationContext)
            stopNow()
            return START_NOT_STICKY
        }
        val capturing = intent?.getBooleanExtra(EXTRA_CAPTURING, false) == true
        ensureChannel(this)
        var type = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK else 0
        if (capturing && Build.VERSION.SDK_INT >= Build.VERSION_CODES.R &&
            ContextCompat.checkSelfPermission(this, Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED
        ) {
            type = type or ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE
        }
        try {
            ServiceCompat.startForeground(this, NOTIFICATION_ID, notification(capturing), type)
        } catch (e: Exception) {
            // Microphone type refused (app not on screen on Android 14+): keep playback.
            Log.w(TAG, "startForeground($type) refused: ${e.javaClass.simpleName}: ${e.message}")
            try {
                ServiceCompat.startForeground(
                    this, NOTIFICATION_ID, notification(capturing),
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK else 0,
                )
            } catch (e2: Exception) {
                Log.w(TAG, "startForeground refused: ${e2.javaClass.simpleName}: ${e2.message}")
                stopSelf(startId)
            }
        }
        return START_NOT_STICKY
    }

    private fun stopNow() {
        ServiceCompat.stopForeground(this, ServiceCompat.STOP_FOREGROUND_REMOVE)
        stopSelf()
    }

    private fun notification(capturing: Boolean): Notification {
        val stop = android.app.PendingIntent.getService(
            this, 1, Intent(this, AudioForegroundService::class.java).setAction(ACTION_STOP_SERVER),
            android.app.PendingIntent.FLAG_IMMUTABLE,
        )
        return NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(if (capturing) android.R.drawable.ic_btn_speak_now else android.R.drawable.ic_lock_silent_mode_off)
            .setContentTitle(getString(R.string.audio_notif_title))
            .setContentText(getString(if (capturing) R.string.audio_notif_text_mic else R.string.audio_notif_text))
            .setOngoing(true)
            .setSilent(true)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .addAction(0, getString(R.string.audio_action_stop), stop)
            .build()
    }

    companion object {
        private const val TAG = "AudioFgs"
        private const val CHANNEL_ID = "minis_audio"
        private const val NOTIFICATION_ID = 4411
        private const val ACTION_STOP_SERVER = "com.openminis.app.audio.STOP"
        private const val EXTRA_CAPTURING = "capturing"
        private const val IDLE_STOP_MS = 20_000L

        private val handler = Handler(Looper.getMainLooper())
        private var pendingStop: Runnable? = null
        private var startedCapturing: Boolean? = null

        /** Called on every playback/capture change of [AudioHost]. */
        fun update(context: Context, playing: Boolean, capturing: Boolean) {
            val app = context.applicationContext
            handler.post {
                pendingStop?.let { handler.removeCallbacks(it) }
                pendingStop = null
                if (playing || capturing) {
                    if (startedCapturing == capturing) return@post
                    startedCapturing = capturing
                    try {
                        ContextCompat.startForegroundService(
                            app,
                            Intent(app, AudioForegroundService::class.java).putExtra(EXTRA_CAPTURING, capturing),
                        )
                    } catch (e: Exception) {
                        startedCapturing = null
                        Log.w(TAG, "could not start: ${e.javaClass.simpleName}: ${e.message}")
                    }
                } else if (startedCapturing != null) {
                    val r = Runnable {
                        startedCapturing = null
                        app.stopService(Intent(app, AudioForegroundService::class.java))
                    }
                    pendingStop = r
                    handler.postDelayed(r, IDLE_STOP_MS)
                }
            }
        }

        private fun ensureChannel(context: Context) {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return
            val nm = context.getSystemService(NotificationManager::class.java) ?: return
            if (nm.getNotificationChannel(CHANNEL_ID) != null) return
            nm.createNotificationChannel(
                NotificationChannel(CHANNEL_ID, context.getString(R.string.audio_notif_channel), NotificationManager.IMPORTANCE_LOW),
            )
        }
    }
}
