package com.openminis.app.display

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.hardware.display.DisplayManager
import android.os.Bundle
import android.view.Choreographer
import android.view.Display
import android.view.SurfaceHolder
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Keyboard
import androidx.compose.material.icons.filled.MoreVert
import androidx.compose.material.icons.filled.PowerSettingsNew
import androidx.compose.material.icons.filled.Settings
import androidx.compose.material.icons.filled.Terminal
import androidx.compose.material.icons.filled.TouchApp
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.ComposeView
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.lifecycle.lifecycleScope
import com.openminis.app.MainActivity
import com.openminis.app.R
import com.openminis.app.ui.theme.MinisTheme
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.launch

/**
 * The Linux desktop screen: a fullscreen SurfaceView showing the nested
 * guest compositor, with a small overlay for the keyboard, touch mode,
 * settings, the app's terminal and stop. The session itself (host server,
 * guest compositor) outlives this Activity.
 *
 * It runs in a task of its own (taskAffinity in the manifest), so it can sit
 * beside the app's terminal in split screen; it keeps drawing while visible
 * but not focused (visibility follows onStart/onStop, not onResume/onPause).
 */
class DisplayActivity : ComponentActivity(), SurfaceHolder.Callback, Choreographer.FrameCallback {

    private lateinit var settings: DisplaySettings
    private lateinit var input: DisplayInputController
    private lateinit var surfaceView: DisplaySurfaceView
    private var surfaceReady = false
    private var vsyncRunning = false
    private var external: ExternalDisplayOutput? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        settings = DisplaySettingsStore.load(this)
        WindowCompat.setDecorFitsSystemWindows(window, false)
        if (settings.keepScreenOn) window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        window.attributes = window.attributes.apply {
            layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
        }
        hideSystemBars()

        input = DisplayInputController(settings.touchMode)
        surfaceView = DisplaySurfaceView(this, input)
        surfaceView.holder.addCallback(this)

        val root = FrameLayout(this)
        root.setBackgroundColor(android.graphics.Color.BLACK)
        root.addView(surfaceView, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
        val overlay = ComposeView(this).apply {
            setContent { MinisTheme(darkTheme = true) { Overlay() } }
        }
        root.addView(overlay, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
        setContentView(root)

        WaylandHost.onGuestClipboardText = { text ->
            runOnUiThread {
                getSystemService(ClipboardManager::class.java)?.setPrimaryClip(ClipData.newPlainText("Linux", text))
            }
        }
        lifecycleScope.launch {
            WaylandHost.textInput.collectLatest { st ->
                surfaceView.textInputMode = st.enabled
                if (st.enabled) surfaceView.showKeyboard()
            }
        }
        lifecycleScope.launch {
            WaylandHost.pointerLockRequested.collectLatest { lock ->
                if (lock) surfaceView.requestPointerCapture() else surfaceView.releasePointerCapture()
            }
        }

        startSession()
        if (settings.externalDisplay) external = ExternalDisplayOutput(this).also { it.start() }
    }

    private fun startSession() {
        val outputs = if (settings.externalDisplay && ExternalDisplayOutput.findPresentationDisplay(this) != null) 2 else 1
        lifecycleScope.launch {
            if (!DisplaySession.ensureHost(this@DisplayActivity, settings)) return@launch
            if (DisplaySession.state.value !is DisplaySession.State.Running) {
                DisplaySession.startCompositor(this@DisplayActivity, resources.displayMetrics.densityDpi, outputs)
            }
        }
    }

    private fun hideSystemBars() {
        val c = WindowInsetsControllerCompat(window, window.decorView)
        c.hide(WindowInsetsCompat.Type.systemBars())
        c.systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) hideSystemBars()
        WaylandHost.keyboardFocus(0, hasFocus)
    }

    override fun onStart() {
        super.onStart()
        if (surfaceReady) {
            WaylandHost.setVisible(0, true)
            startVsync()
        }
    }

    override fun onResume() {
        super.onResume()
        surfaceView.requestFocus()
        // the host may have started after the clipboard changed
        getSystemService(ClipboardManager::class.java)?.primaryClip?.getItemAt(0)?.coerceToText(this)?.let {
            if (it.isNotEmpty()) WaylandHost.setHostClipboard(it.toString())
        }
    }

    // Not onPause: in split screen the desktop stays on screen while the
    // other app has focus, and should keep drawing.
    override fun onStop() {
        WaylandHost.setVisible(0, false)
        stopVsync()
        super.onStop()
    }

    /**
     * The app's terminal beside the desktop: in the other half when the
     * screen is already split (or the launcher splits it for an adjacent
     * launch), otherwise on top, with a hint on how to split.
     */
    private fun openTerminal() {
        val intent = Intent(Intent.ACTION_VIEW, Uri.parse("minis://open_terminal"), this, MainActivity::class.java)
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_LAUNCH_ADJACENT)
        val wasSplit = isInMultiWindowMode
        runCatching { startActivity(intent) }
            .onFailure { Toast.makeText(this, it.message ?: it.javaClass.simpleName, Toast.LENGTH_LONG).show(); return }
        if (!wasSplit) {
            lifecycleScope.launch {
                delay(800)
                if (!isInMultiWindowMode) {
                    Toast.makeText(applicationContext, R.string.display_terminal_split_hint, Toast.LENGTH_LONG).show()
                }
            }
        }
    }

    override fun onDestroy() {
        external?.stop()
        external = null
        input.release()
        if (WaylandHost.onGuestClipboardText != null) WaylandHost.onGuestClipboardText = null
        super.onDestroy()
    }

    // ------------------------------------------------------------ surface

    override fun surfaceCreated(holder: SurfaceHolder) {}

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        surfaceReady = true
        WaylandHost.setOutputInfo(0, outputInfo(display, width, height))
        WaylandHost.setWindow(0, holder.surface, width, height)
        WaylandHost.setVisible(0, true)
        startVsync()
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        surfaceReady = false
        stopVsync()
        WaylandHost.setVisible(0, false)
        WaylandHost.setWindow(0, null, 0, 0)
    }

    private fun outputInfo(d: Display?, width: Int, height: Int): OutputInfo {
        val m = resources.displayMetrics
        val refresh = ((d?.refreshRate ?: 60f) * 1000).toInt()
        return OutputInfo(
            refreshMilliHz = refresh,
            physicalWidthMm = (width / m.xdpi * 25.4f).toInt(),
            physicalHeightMm = (height / m.ydpi * 25.4f).toInt(),
            scale120 = settings.effectiveGuestScale120(m.densityDpi),
            renderDivisor120 = settings.renderDivisor120(),
            description = "${android.os.Build.MANUFACTURER} ${android.os.Build.MODEL}",
        )
    }

    // -------------------------------------------------------------- vsync

    private fun startVsync() {
        if (vsyncRunning) return
        vsyncRunning = true
        Choreographer.getInstance().postFrameCallback(this)
    }

    private fun stopVsync() {
        vsyncRunning = false
        Choreographer.getInstance().removeFrameCallback(this)
    }

    override fun doFrame(frameTimeNanos: Long) {
        if (!vsyncRunning) return
        WaylandHost.vsync(0, frameTimeNanos)
        external?.vsync(frameTimeNanos)
        Choreographer.getInstance().postFrameCallback(this)
    }

    // ------------------------------------------------------------ overlay

    @Composable
    private fun Overlay() {
        val state by DisplaySession.state.collectAsState()
        val firstFrame by WaylandHost.firstFrame.collectAsState()
        var expanded by remember { mutableStateOf(false) }
        var showSettings by remember { mutableStateOf(false) }
        var touchMode by remember { mutableStateOf(settings.touchMode) }
        var log by remember { mutableStateOf("") }

        LaunchedEffect(state, firstFrame) {
            while (!firstFrame) {
                log = DisplaySession.recentOutput(40)
                delay(1000)
            }
        }

        Box(Modifier.fillMaxSize()) {
            if (!firstFrame) {
                Column(
                    Modifier.align(Alignment.Center).padding(24.dp).fillMaxWidth(),
                    horizontalAlignment = Alignment.CenterHorizontally,
                ) {
                    Text(statusText(state), color = Color.White, style = MaterialTheme.typography.titleMedium)
                    if (log.isNotBlank()) {
                        Text(
                            log.takeLast(4000),
                            color = Color(0xFFB0B0B0),
                            fontFamily = FontFamily.Monospace,
                            fontSize = 10.sp,
                            modifier = Modifier.padding(top = 12.dp).heightIn(max = 320.dp).verticalScroll(rememberScrollState()),
                        )
                    }
                    if (state is DisplaySession.State.Stopped || state is DisplaySession.State.Failed) {
                        Button(onClick = { startSession() }, modifier = Modifier.padding(top = 12.dp)) {
                            Text(stringResource(R.string.display_action_start))
                        }
                        TextButton(onClick = { openTerminal() }) {
                            Text(stringResource(R.string.display_action_terminal), color = Color.White)
                        }
                    }
                }
            }
            Row(
                Modifier.align(Alignment.TopEnd).padding(8.dp)
                    .background(Color(0x66000000), RoundedCornerShape(20.dp)),
                horizontalArrangement = Arrangement.End,
            ) {
                if (expanded) {
                    IconButton(onClick = { surfaceView.showKeyboard() }) {
                        Icon(Icons.Filled.Keyboard, stringResource(R.string.display_action_keyboard), tint = Color.White)
                    }
                    IconButton(onClick = {
                        touchMode = if (touchMode == TouchMode.DIRECT) TouchMode.TRACKPAD else TouchMode.DIRECT
                        input.touchMode = touchMode
                        settings = settings.copy(touchMode = touchMode)
                        DisplaySettingsStore.save(this@DisplayActivity, settings)
                    }) {
                        Icon(
                            Icons.Filled.TouchApp,
                            stringResource(if (touchMode == TouchMode.DIRECT) R.string.display_touch_direct else R.string.display_touch_trackpad),
                            tint = if (touchMode == TouchMode.TRACKPAD) MaterialTheme.colorScheme.primary else Color.White,
                        )
                    }
                    IconButton(onClick = { openTerminal() }) {
                        Icon(Icons.Filled.Terminal, stringResource(R.string.display_action_terminal), tint = Color.White)
                    }
                    IconButton(onClick = { showSettings = true }) {
                        Icon(Icons.Filled.Settings, stringResource(R.string.display_settings_title), tint = Color.White)
                    }
                    IconButton(onClick = {
                        DisplaySession.stopCompositor(this@DisplayActivity)
                        finish()
                    }) {
                        Icon(Icons.Filled.PowerSettingsNew, stringResource(R.string.display_action_stop), tint = Color.White)
                    }
                }
                IconButton(onClick = { expanded = !expanded }) {
                    Icon(Icons.Filled.MoreVert, null, tint = Color.White)
                }
            }
        }
        if (showSettings) {
            DisplaySettingsDialog(settings, onDismiss = { showSettings = false }) { updated ->
                settings = updated
                DisplaySettingsStore.save(this@DisplayActivity, updated)
                input.touchMode = updated.touchMode
                touchMode = updated.touchMode
            }
        }
    }

    @Composable
    private fun statusText(state: DisplaySession.State): String = when (state) {
        DisplaySession.State.Stopped -> stringResource(R.string.display_status_stopped)
        DisplaySession.State.Starting -> stringResource(R.string.display_status_starting)
        is DisplaySession.State.Running -> stringResource(R.string.display_status_waiting)
        is DisplaySession.State.Failed -> stringResource(R.string.display_status_failed, state.message)
    }

    companion object {
        fun open(context: Context) {
            context.startActivity(Intent(context, DisplayActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
        }
    }
}

@Composable
internal fun DisplaySettingsDialog(initial: DisplaySettings, onDismiss: () -> Unit, onChange: (DisplaySettings) -> Unit) {
    var s by remember { mutableStateOf(initial) }
    var checks by remember { mutableStateOf<String?>(null) }
    fun update(n: DisplaySettings) {
        s = n
        onChange(n)
    }
    AlertDialog(
        onDismissRequest = onDismiss,
        confirmButton = { TextButton(onClick = onDismiss) { Text(stringResource(R.string.display_settings_done)) } },
        title = { Text(stringResource(R.string.display_settings_title)) },
        text = {
            Column(Modifier.verticalScroll(rememberScrollState())) {
                Text(stringResource(R.string.display_settings_restart_note), style = MaterialTheme.typography.bodySmall)
                ChoiceRow(stringResource(R.string.display_setting_compositor), GuestCompositor.entries.map { it.id }, s.compositor.id) {
                    update(s.copy(compositor = GuestCompositor.fromId(it)))
                }
                ChoiceRow(stringResource(R.string.display_setting_render_scale), listOf("100", "75", "50"), s.renderScalePercent.toString()) {
                    update(s.copy(renderScalePercent = it.toInt()))
                }
                ChoiceRow(
                    stringResource(R.string.display_setting_guest_scale),
                    listOf("auto", "1", "1.5", "2", "2.5", "3"),
                    if (s.guestScale120 == 0) "auto" else DisplaySessionEnv.formatScale(s.guestScale120),
                ) {
                    update(s.copy(guestScale120 = if (it == "auto") 0 else (it.toFloat() * 120).toInt()))
                }
                SwitchRow(stringResource(R.string.display_setting_trackpad), s.touchMode == TouchMode.TRACKPAD) {
                    update(s.copy(touchMode = if (it) TouchMode.TRACKPAD else TouchMode.DIRECT))
                }
                SwitchRow(stringResource(R.string.display_setting_gpu), s.gpuAcceleration) { update(s.copy(gpuAcceleration = it)) }
                SwitchRow(stringResource(R.string.display_setting_zero_copy), s.zeroCopy) { update(s.copy(zeroCopy = it)) }
                SwitchRow(stringResource(R.string.display_setting_compositor_zero_copy), s.compositorZeroCopy) {
                    update(s.copy(compositorZeroCopy = it))
                }
                SwitchRow(stringResource(R.string.display_setting_client_zero_copy), s.clientZeroCopy) { update(s.copy(clientZeroCopy = it)) }
                SwitchRow(stringResource(R.string.display_setting_copy_fallback), s.dmabufCopyFallback) {
                    update(s.copy(dmabufCopyFallback = it))
                }
                SwitchRow(stringResource(R.string.display_setting_linear), s.linearOnly) { update(s.copy(linearOnly = it)) }
                SwitchRow(stringResource(R.string.display_setting_swizzle), s.cpuSwizzle) { update(s.copy(cpuSwizzle = it)) }
                SwitchRow(stringResource(R.string.display_setting_external), s.externalDisplay) { update(s.copy(externalDisplay = it)) }
                SwitchRow(stringResource(R.string.display_setting_keep_on), s.keepScreenOn) { update(s.copy(keepScreenOn = it)) }
                SwitchRow(stringResource(R.string.display_setting_debug), s.debugLog) { update(s.copy(debugLog = it)) }
                TextButton(onClick = { checks = WaylandHost.hostChecks() }) {
                    Text(stringResource(R.string.display_host_checks))
                }
                checks?.let {
                    Text(it, fontFamily = FontFamily.Monospace, fontSize = 10.sp)
                }
            }
        },
    )
}

@Composable
private fun SwitchRow(label: String, checked: Boolean, onChange: (Boolean) -> Unit) {
    Row(Modifier.fillMaxWidth().padding(vertical = 4.dp), verticalAlignment = Alignment.CenterVertically) {
        Text(label, Modifier.weight(1f))
        Switch(checked = checked, onCheckedChange = onChange)
    }
}

@Composable
private fun ChoiceRow(label: String, options: List<String>, selected: String, onSelect: (String) -> Unit) {
    Column(Modifier.fillMaxWidth().padding(vertical = 4.dp)) {
        Text(label)
        Row {
            for (o in options) {
                TextButton(onClick = { onSelect(o) }) {
                    Text(o, color = if (o == selected) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.onSurface)
                }
            }
        }
    }
}

/**
 * Milestone 7: a second output on an external display (USB-C monitor,
 * wireless display). Android shows it through a [android.app.Presentation]
 * with its own SurfaceView, which becomes slot 1 of the host. The guest
 * compositor creates a second output when the session starts with
 * MINIS_DISPLAY_OUTPUTS=2.
 */
class ExternalDisplayOutput(private val activity: ComponentActivity) : DisplayManager.DisplayListener {
    private val dm = activity.getSystemService(DisplayManager::class.java)
    private var presentation: android.app.Presentation? = null
    private var surfaceReady = false

    fun start() {
        dm?.registerDisplayListener(this, null)
        findPresentationDisplay(activity)?.let { show(it) }
    }

    fun stop() {
        dm?.unregisterDisplayListener(this)
        dismiss()
    }

    fun vsync(frameTimeNanos: Long) {
        if (surfaceReady) WaylandHost.vsync(1, frameTimeNanos)
    }

    private fun show(display: Display) {
        if (presentation != null) return
        val p = object : android.app.Presentation(activity, display) {
            override fun onCreate(savedInstanceState: Bundle?) {
                super.onCreate(savedInstanceState)
                val sv = android.view.SurfaceView(context)
                sv.holder.addCallback(object : SurfaceHolder.Callback {
                    override fun surfaceCreated(holder: SurfaceHolder) {}
                    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
                        val m = context.resources.displayMetrics
                        WaylandHost.setSlotExists(1, true)
                        WaylandHost.setOutputInfo(
                            1,
                            OutputInfo(
                                refreshMilliHz = (display.refreshRate * 1000).toInt(),
                                physicalWidthMm = (width / m.xdpi * 25.4f).toInt(),
                                physicalHeightMm = (height / m.ydpi * 25.4f).toInt(),
                                scale120 = 120,
                                renderDivisor120 = 120,
                                description = display.name ?: "External display",
                            ),
                        )
                        WaylandHost.setWindow(1, holder.surface, width, height)
                        WaylandHost.setVisible(1, true)
                        surfaceReady = true
                    }
                    override fun surfaceDestroyed(holder: SurfaceHolder) {
                        surfaceReady = false
                        WaylandHost.setVisible(1, false)
                        WaylandHost.setWindow(1, null, 0, 0)
                    }
                })
                setContentView(sv)
                window?.decorView?.systemUiVisibility = View.SYSTEM_UI_FLAG_FULLSCREEN
            }
        }
        presentation = p
        runCatching { p.show() }.onFailure { presentation = null }
    }

    private fun dismiss() {
        presentation?.let { runCatching { it.dismiss() } }
        presentation = null
        if (surfaceReady) {
            surfaceReady = false
            WaylandHost.setWindow(1, null, 0, 0)
        }
        WaylandHost.setSlotExists(1, false)
    }

    override fun onDisplayAdded(displayId: Int) {
        findPresentationDisplay(activity)?.let { show(it) }
    }

    override fun onDisplayRemoved(displayId: Int) {
        val d = presentation?.display ?: return
        if (d.displayId == displayId) dismiss()
    }

    override fun onDisplayChanged(displayId: Int) {}

    companion object {
        fun findPresentationDisplay(context: Context): Display? =
            context.getSystemService(DisplayManager::class.java)
                ?.getDisplays(DisplayManager.DISPLAY_CATEGORY_PRESENTATION)
                ?.firstOrNull { it.displayId != Display.DEFAULT_DISPLAY }
    }
}
