package com.openminis.app.ui.terminal.termux

import android.content.Context
import android.util.TypedValue
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.ui.Modifier
import androidx.compose.ui.viewinterop.AndroidView
import com.openminis.app.ui.terminal.rememberJetBrainsMonoTypeface
import com.termux.view.TerminalView

/**
 * The terminal screen's view. [fontSizeSp] can change (pinch zoom); the view
 * re-measures and the shell gets the new size through
 * [ScreenTerminalSession.updateSize].
 */
@Composable
fun MinisTerminalView(
    session: ScreenTerminalSession,
    client: MinisTerminalViewClient,
    fontSizeSp: Int,
    onFocusChanged: (Boolean) -> Unit,
    modifier: Modifier = Modifier,
) {
    val typeface = rememberJetBrainsMonoTypeface()
    AndroidView(
        modifier = modifier,
        factory = { ctx ->
            TerminalView(ctx, null).apply {
                isFocusable = true
                isFocusableInTouchMode = true
                setTerminalViewClient(client)
                // The renderer must exist before the first layout.
                setTextSize(spToPx(ctx, fontSizeSp))
                setTypeface(typeface)
                setOnFocusChangeListener { _, hasFocus -> onFocusChanged(hasFocus) }
                client.view = this
                session.attachView(this)
                attachSession(session)
                tag = fontSizeSp
            }
        },
        update = { view ->
            if (view.tag != fontSizeSp) {
                view.tag = fontSizeSp
                view.setTextSize(spToPx(view.context, fontSizeSp))
            }
        },
    )
    // [PERF-261210-03] The cursor blinks only while the screen is in front: the
    // blinker re-posts itself every 500 ms on the main thread.
    val lifecycle = androidx.lifecycle.compose.LocalLifecycleOwner.current.lifecycle
    DisposableEffect(session, client, lifecycle) {
        val observer = androidx.lifecycle.LifecycleEventObserver { _, event ->
            when (event) {
                androidx.lifecycle.Lifecycle.Event.ON_RESUME -> client.view?.setTerminalCursorBlinkerState(true, true)
                androidx.lifecycle.Lifecycle.Event.ON_PAUSE -> client.view?.setTerminalCursorBlinkerState(false, true)
                else -> {}
            }
        }
        lifecycle.addObserver(observer)
        onDispose {
            lifecycle.removeObserver(observer)
            client.view?.setTerminalCursorBlinkerState(false, true)
            client.view = null
            session.attachView(null)
        }
    }
}

private fun spToPx(context: Context, sp: Int): Int =
    TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_SP, sp.toFloat(), context.resources.displayMetrics).toInt()
