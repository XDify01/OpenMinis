package com.openminis.app.ui.terminal

import com.openminis.app.R
import androidx.compose.ui.res.stringResource

import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.imePadding
import androidx.compose.foundation.layout.navigationBars
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.systemBars
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.KeyboardArrowLeft
import androidx.compose.material.icons.automirrored.filled.KeyboardArrowRight
import androidx.compose.material.icons.automirrored.filled.KeyboardTab
import androidx.compose.material.icons.filled.Brush
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.Eject
import androidx.compose.material.icons.filled.KeyboardArrowDown
import androidx.compose.material.icons.filled.KeyboardArrowUp
import androidx.compose.material.icons.filled.KeyboardHide
import androidx.compose.material.icons.outlined.Cancel
import androidx.compose.material.icons.outlined.Keyboard
import androidx.compose.material.icons.outlined.PauseCircle
import androidx.compose.material3.Icon
import androidx.compose.material3.Text
import androidx.compose.ui.platform.LocalConfiguration
import android.content.res.Configuration
import android.content.Context
import androidx.compose.material.icons.outlined.ContentCopy
import androidx.compose.ui.platform.LocalContext
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.openminis.app.sandbox.TerminalSession
import com.openminis.app.terminal.MinisOpenUrlBroker
import com.openminis.app.ui.terminal.termux.MinisTerminalView
import com.openminis.app.ui.terminal.termux.MinisTerminalViewClient
import com.openminis.app.ui.terminal.termux.ScreenTerminalSession
import com.openminis.app.ui.terminal.termux.TerminalText
import com.termux.terminal.KeyHandler
import com.termux.terminal.TerminalEmulator
import android.view.KeyEvent

// iOS-matched palette
private val TerminalBg = Color(0xFF000000)
private val TerminalFg = Color(0xFFD4D4D4)
private val TerminalGreen = Color(0xFF34C759)
private val AccessoryBg = Color(0xFF1F1F1F)
private val AccButtonBg = Color(0xFF404040)
private val AccButtonActive = Color(0xFF007AFF)
private val TopButtonBg = Color(0xFF2C2C2E)

@Composable
fun TerminalScreen(
    terminalSession: TerminalSession,
    onBack: () -> Unit,
    initCommand: String? = null,
    /**
     * When non-null, binds this terminal to the given chat session —
     * TerminalSession.start() will chdir into /var/minis and pick up the
     * session's env vars (mirrors iOS "Open Terminal" from chat).
     */
    sessionId: String? = null,
) {
    val context = LocalContext.current
    var ctrlActive by remember { mutableStateOf(false) }
    var keyboardFocused by remember { mutableStateOf(false) }
    var fontSizeSp by remember { mutableStateOf(DEFAULT_FONT_SP) }
    // The shell starts once the view knows its size in cells, so it boots at
    // the right size instead of 80x24 and a resize.
    var sized by remember { mutableStateOf(false) }

    // Termux's emulator + view on top of the app's own PTY session: output
    // goes in through feed(), keys and the emulator's replies come back here.
    val viewSession = remember(terminalSession) {
        ScreenTerminalSession(
            context = context,
            toPty = { bytes -> terminalSession.sendRawBytes(bytes) },
            onSized = { cols, rows ->
                terminalSession.setWindowSize(cols, rows)
                sized = true
            },
        )
    }
    val viewClient = remember {
        MinisTerminalViewClient(
            context = context,
            consumeCtrl = {
                val on = ctrlActive
                if (on) ctrlActive = false
                on
            },
            onFontSizeChange = { delta ->
                fontSizeSp = (fontSizeSp + delta).coerceIn(MIN_FONT_SP, MAX_FONT_SP)
            },
        )
    }

    // Pipe PTY output → emulator. Collected on the main thread, where the view
    // draws; subscribed before the shell starts so the first prompt is not lost.
    LaunchedEffect(terminalSession) {
        terminalSession.outputBytes.collect { bytes -> viewSession.feed(bytes) }
    }

    // Clear emulator when session clearOutput() ticks.
    val clearVersion by terminalSession.clearVersion.collectAsStateEffect()
    LaunchedEffect(clearVersion) {
        if (clearVersion > 0) viewSession.clearScreen()
    }

    // Start session + optional initCommand, once the view is sized.
    LaunchedEffect(sized) {
        if (!sized) return@LaunchedEffect
        if (!terminalSession.isRunning) {
            val em = viewSession.currentEmulator
            terminalSession.start(
                sessionId = sessionId,
                initialCols = em?.mColumns ?: TerminalSession.DEFAULT_COLS,
                initialRows = em?.mRows ?: TerminalSession.DEFAULT_ROWS,
            )
        }
        if (!initCommand.isNullOrBlank()) {
            // Pre-fill at the prompt without newline so the user can review.
            kotlinx.coroutines.delay(500)
            terminalSession.sendText(initCommand)
        }
    }

    // T-android-terminal-keyboard-3a8f5e0b: Do NOT auto-focus the terminal on
    // open. Force-popping the IME on entry put the keyboard over output the
    // user only wanted to read, and fought the back gesture (the first press
    // hid the IME, a focus restore re-popped it). The user taps the terminal,
    // or the keyboard toggle in the accessory bar, to type.

    // [T-android-terminal-enter-keeps-focus] ...but DO auto-focus when a
    // hardware keyboard is attached: there is no IME to pop, and without focus
    // the keys the user presses go nowhere.
    // [T-android-hwkeyboard-virtual-false-positive] Same rule as the chat
    // composer — see HardwareKeyboard. Configuration.keyboard alone also
    // counts virtual HID keyboards (scrcpy --uhid), which would auto-focus the
    // terminal on a touch-only phone.
    val hasHardwareKeyboard = com.openminis.app.ui.components.rememberHasHardwareKeyboard()
    LaunchedEffect(hasHardwareKeyboard) {
        if (hasHardwareKeyboard) viewClient.view?.requestFocus()
    }

    DisposableEffect(Unit) {
        onDispose { terminalSession.stop() }
    }

    // Claim the broker while the fullscreen terminal is up so ChatScreen
    // (still composed underneath this destination's stack) doesn't try to
    // present its own preview sheet on top — mirrors iOS ISHTerminalView.
    DisposableEffect(Unit) {
        MinisOpenUrlBroker.setTerminalVisible(true)
        onDispose { MinisOpenUrlBroker.setTerminalVisible(false) }
    }

    // OSC 1337 MinisOpenURL emitted by `/usr/local/bin/minis-open` is picked
    // out of the PTY stream by ScreenTerminalSession and forwarded to
    // MinisOpenUrlBroker. From the standalone terminal we only route web
    // schemes (http(s)/about) into an in-app WebView preview; minis://-style
    // chat resources need ChatScreen's resolver and aren't reachable here, so
    // we still consume them to avoid leaking a stale pendingUrl back to chat
    // on next attach.
    var previewUrl by remember { mutableStateOf<String?>(null) }
    val pendingUrl by MinisOpenUrlBroker.pendingUrl.collectAsStateEffect()
    LaunchedEffect(pendingUrl) {
        val uri = pendingUrl ?: return@LaunchedEffect
        if (MinisOpenUrlBroker.isWebScheme(uri.scheme)) {
            previewUrl = uri.toString()
        }
        MinisOpenUrlBroker.consume()
    }

    // T290: Layered layout — top bar fixed, terminal fills middle, accessory
    // bar pinned to bottom and lifted above the IME via Modifier.imePadding()
    // (windowSoftInputMode=adjustResize + edge-to-edge report the IME inset).
    val accessoryBarHeightDp = 40.dp

    /** Bytes from the accessory bar, as if typed. */
    fun sendKeys(bytes: ByteArray) = terminalSession.sendRawBytes(bytes)

    /** A key the emulator encodes itself (arrows follow the cursor-key mode a program set). */
    fun sendKeyCode(keyCode: Int) {
        val em = viewSession.currentEmulator ?: return
        val code = KeyHandler.getCode(keyCode, 0, em.isCursorKeysApplicationMode, em.isKeypadApplicationMode)
            ?: return
        terminalSession.sendRawBytes(code.toByteArray(Charsets.UTF_8))
    }

    Box(modifier = Modifier.fillMaxSize().background(TerminalBg)) {
        // Main content: top bar + terminal. imePadding() lifts the terminal
        // above the keyboard so it's never covered.
        Column(
            modifier = Modifier
                .fillMaxSize()
                .windowInsetsPadding(WindowInsets.systemBars)
                .imePadding()
                .padding(bottom = accessoryBarHeightDp),
        ) {
            Spacer(modifier = Modifier.height(52.dp))
            MinisTerminalView(
                session = viewSession,
                client = viewClient,
                fontSizeSp = fontSizeSp,
                onFocusChanged = { keyboardFocused = it },
                modifier = Modifier.weight(1f).fillMaxWidth(),
            )
        }

        // Top bar pinned at top — never moves with IME.
        Box(
            modifier = Modifier
                .fillMaxWidth()
                .align(Alignment.TopStart)
                .windowInsetsPadding(WindowInsets.systemBars)
                .height(52.dp)
                .background(TerminalBg),
        ) {
            TerminalTopBar(
                onClose = {
                    terminalSession.stop()
                    onBack()
                },
                onClear = {
                    // T310: send Ctrl+U (NAK, 0x15) so readline kills any
                    // half-typed line in the shell. Otherwise those chars
                    // stay in the line buffer and get prepended to the
                    // user's next command after the visual clear.
                    terminalSession.sendRawBytes(byteArrayOf(0x15))
                    terminalSession.clearOutput()
                    viewSession.clearScreen()
                },
            )
        }

        // T290: accessory bar — anchored to bottom of the parent Box and
        // lifted above the IME via imePadding(). When the keyboard is
        // closed, windowInsetsPadding(navigationBars) keeps it above the
        // gesture / nav bar.
        Box(
            modifier = Modifier
                .fillMaxWidth()
                .align(Alignment.BottomCenter)
                .imePadding()
                .windowInsetsPadding(WindowInsets.navigationBars),
        ) {
            KeyboardAccessoryBar(
                ctrlActive = ctrlActive,
                keyboardVisible = keyboardFocused,
                onCtrlToggle = { ctrlActive = !ctrlActive },
                onToggleKeyboard = {
                    if (keyboardFocused) viewClient.hideKeyboard() else viewClient.showKeyboard()
                },
                onCopyAll = { viewSession.currentEmulator?.let { copyAllToClipboard(context, it) } },
                onSendRaw = ::sendKeys,
                onArrow = { dir ->
                    sendKeyCode(
                        when (dir) {
                            'A' -> KeyEvent.KEYCODE_DPAD_UP
                            'B' -> KeyEvent.KEYCODE_DPAD_DOWN
                            'C' -> KeyEvent.KEYCODE_DPAD_RIGHT
                            else -> KeyEvent.KEYCODE_DPAD_LEFT
                        },
                    )
                },
            )
        }

        previewUrl?.let { url ->
            com.openminis.app.ui.components.UrlPreviewSheet(
                url = url,
                onDismiss = { previewUrl = null },
            )
        }
    }
}

private const val DEFAULT_FONT_SP = 13
private const val MIN_FONT_SP = 8
private const val MAX_FONT_SP = 28

// ── Tiny helper: collectAsState for StateFlow<Int> without pulling all of androidx.lifecycle ──
@Composable
private fun <T> kotlinx.coroutines.flow.StateFlow<T>.collectAsStateEffect(): androidx.compose.runtime.State<T> {
    val state = remember { androidx.compose.runtime.mutableStateOf(value) }
    LaunchedEffect(this) { collect { state.value = it } }
    return state
}

// ─── Top bar ──────────────────────────────────────────────────────────────────

@Composable
private fun TerminalTopBar(
    onClose: () -> Unit,
    onClear: () -> Unit,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .background(TerminalBg)
            .padding(horizontal = 12.dp, vertical = 8.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        CircularIconButton(
            icon = Icons.Default.Close,
            contentDescription = stringResource(R.string.common_close),
            tint = TerminalFg,
            onClick = onClose,
        )
        Spacer(modifier = Modifier.weight(1f))
        Text(
            stringResource(R.string.terminal_title),
            color = TerminalFg,
            style = TextStyle(
                fontFamily = JetBrainsMonoFontFamily,
                fontSize = 16.sp,
            ),
        )
        Spacer(modifier = Modifier.weight(1f))
        CircularIconButton(
            icon = Icons.Default.Brush,
            contentDescription = stringResource(R.string.terminal_clear),
            tint = TerminalGreen,
            onClick = onClear,
        )
    }
}

@Composable
private fun CircularIconButton(
    icon: ImageVector,
    contentDescription: String,
    tint: Color,
    onClick: () -> Unit,
) {
    Box(
        modifier = Modifier
            .size(36.dp)
            .clip(CircleShape)
            .background(TopButtonBg)
            .clickable(onClick = onClick),
        contentAlignment = Alignment.Center,
    ) {
        Icon(
            imageVector = icon,
            contentDescription = contentDescription,
            tint = tint,
            modifier = Modifier.size(18.dp),
        )
    }
}

// ─── Copy All (#451) ──────────────────────────────────────────────────────────

/**
 * [#451] The terminal's whole output (scrollback + screen) to the clipboard,
 * with a Toast. Runs on the main thread, which is also where the PTY output is
 * fed, so the buffer is not changing underneath.
 */
private fun copyAllToClipboard(context: Context, emulator: TerminalEmulator) {
    val text = TerminalText.copyAll(emulator)
    if (text.isEmpty()) return
    ScreenTerminalSession.copyToClipboard(context, text, R.string.terminal_copied_all)
}

// ─── Keyboard accessory bar ───────────────────────────────────────────────────

@Composable
private fun KeyboardAccessoryBar(
    ctrlActive: Boolean,
    keyboardVisible: Boolean,
    onCtrlToggle: () -> Unit,
    onToggleKeyboard: () -> Unit,
    onCopyAll: () -> Unit,
    onSendRaw: (ByteArray) -> Unit,
    onArrow: (Char) -> Unit,
) {
    val scrollState = rememberScrollState()
    Box(
        modifier = Modifier
            .fillMaxWidth()
            .padding(vertical = 4.dp)
            .clip(RoundedCornerShape(12.dp))
            .background(AccessoryBg),
    ) {
        Row(
            modifier = Modifier
                .horizontalScroll(scrollState)
                .padding(horizontal = 12.dp, vertical = 6.dp),
            horizontalArrangement = Arrangement.spacedBy(10.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
        QuickCommandButton(
            label = stringResource(if (keyboardVisible) R.string.terminal_hide_keyboard else R.string.terminal_show_keyboard),
            icon = if (keyboardVisible) Icons.Default.KeyboardHide else Icons.Outlined.Keyboard,
            onClick = onToggleKeyboard,
        )
        // [#451] Copy the whole output (scrollback + screen). Here rather
        // than in the top bar, where it would sit next to Clear.
        QuickCommandButton(
            label = stringResource(R.string.terminal_copy_all),
            icon = Icons.Outlined.ContentCopy,
            onClick = onCopyAll,
        )
        QuickCommandButton("Esc", iconText = "⎋") { onSendRaw(byteArrayOf(0x1B)) }
        QuickCommandButton("Tab", icon = Icons.AutoMirrored.Filled.KeyboardTab) { onSendRaw(byteArrayOf(0x09)) }
        // [T-android-shell-toolbar-enter-key] The soft keyboard's Return
        // inserts a newline inside the terminal, so it can't send a real
        // carriage return to run a command line / trigger an in-CLI prompt.
        // This writes CR (0x0D) on the same raw-PTY path as Esc/Tab/C-c.
        // Placed right after Tab, mirroring iOS fa3d2f8c.
        QuickCommandButton("⏎", iconText = "⏎") { onSendRaw(byteArrayOf(0x0D)) }
        QuickCommandButton("Ctrl", iconText = "^", isActive = ctrlActive, onClick = onCtrlToggle)
        QuickCommandButton("\u2191", icon = Icons.Default.KeyboardArrowUp) { onArrow('A') }
        QuickCommandButton("\u2193", icon = Icons.Default.KeyboardArrowDown) { onArrow('B') }
        QuickCommandButton("\u2190", icon = Icons.AutoMirrored.Filled.KeyboardArrowLeft) { onArrow('D') }
        QuickCommandButton("\u2192", icon = Icons.AutoMirrored.Filled.KeyboardArrowRight) { onArrow('C') }
        QuickCommandButton("C-c", icon = Icons.Outlined.Cancel) { onSendRaw(byteArrayOf(0x03)) }
        QuickCommandButton("C-d", icon = Icons.Default.Eject) { onSendRaw(byteArrayOf(0x04)) }
        QuickCommandButton("C-z", icon = Icons.Outlined.PauseCircle) { onSendRaw(byteArrayOf(0x1A)) }
        }
    }
}

@Composable
private fun QuickCommandButton(
    label: String,
    icon: ImageVector? = null,
    iconText: String? = null,
    isActive: Boolean = false,
    onClick: () -> Unit,
) {
    val bg = if (isActive) AccButtonActive else AccButtonBg
    val fg = if (isActive) Color.White else TerminalGreen
    Row(
        modifier = Modifier
            .height(28.dp)
            .clip(RoundedCornerShape(6.dp))
            .background(bg)
            .clickable(onClick = onClick)
            .padding(horizontal = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(4.dp),
    ) {
        when {
            icon != null -> Icon(icon, null, tint = fg, modifier = Modifier.size(12.dp))
            iconText != null -> Text(iconText, color = fg, style = TextStyle(fontFamily = JetBrainsMonoFontFamily, fontSize = 11.sp))
        }
        Text(label, color = fg, style = TextStyle(fontFamily = JetBrainsMonoFontFamily, fontSize = 11.sp), maxLines = 1)
    }
}
