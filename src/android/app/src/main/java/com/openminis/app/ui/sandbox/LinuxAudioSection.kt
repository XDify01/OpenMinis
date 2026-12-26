package com.openminis.app.ui.sandbox

import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.GraphicEq
import androidx.compose.material.icons.filled.Mic
import androidx.compose.material.icons.filled.Speed
import androidx.compose.material.icons.automirrored.filled.VolumeUp
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import com.openminis.app.R
import com.openminis.app.audio.AudioHost
import com.openminis.app.audio.AudioLatency
import com.openminis.app.audio.AudioMic
import com.openminis.app.audio.AudioMounts
import com.openminis.app.audio.AudioSession
import com.openminis.app.audio.AudioSettingsStore
import com.openminis.app.audio.MicMode
import com.openminis.app.sandbox.RootfsManager
import com.openminis.app.ui.settings.SettingsRow
import com.openminis.app.ui.settings.SettingsSection
import com.openminis.app.ui.settings.SettingsSwitchRow
import kotlinx.coroutines.delay

private val AUDIO_PURPLE = Color(0xFFAF52DE)

/**
 * Sound for the sandbox (PipeWire bridged to Android audio): server state,
 * start with the sandbox, latency and microphone options.
 */
@Composable
fun LinuxAudioSection() {
    val context = LocalContext.current
    var settings by remember { mutableStateOf(AudioSettingsStore.load(context)) }
    val state by AudioSession.state.collectAsState()
    val connected by AudioHost.connected.collectAsState()
    val playing by AudioHost.playing.collectAsState()
    var micGranted by remember { mutableStateOf(AudioMic.granted(context)) }
    var setUp by remember { mutableStateOf(false) }
    LaunchedEffect(Unit) {
        while (true) {
            setUp = runCatching { AudioMounts.guestSetUp(RootfsManager.getInstance(context).rootfsDir) }.getOrDefault(false)
            micGranted = AudioMic.granted(context)
            delay(2000)
        }
    }

    fun update(new: com.openminis.app.audio.AudioSettings) {
        val old = settings
        settings = new
        AudioSession.apply(context, old, new)
    }

    val serverSubtitle = when (val st = state) {
        is AudioSession.State.Running -> when {
            playing -> stringResource(R.string.audio_state_playing)
            connected -> stringResource(R.string.audio_state_running)
            else -> stringResource(R.string.audio_state_starting)
        }
        AudioSession.State.Starting -> stringResource(R.string.audio_state_starting)
        is AudioSession.State.Failed -> stringResource(R.string.audio_state_failed, st.message)
        AudioSession.State.Stopped ->
            if (setUp) stringResource(R.string.audio_state_stopped) else stringResource(R.string.audio_state_not_set_up)
    }
    val latencyLabel = when (settings.latency) {
        AudioLatency.LOW -> stringResource(R.string.audio_latency_low, settings.latency.estimateMs())
        AudioLatency.NORMAL -> stringResource(R.string.audio_latency_normal, settings.latency.estimateMs())
        AudioLatency.SAFE -> stringResource(R.string.audio_latency_safe, settings.latency.estimateMs())
    }
    val micModeLabel = when (settings.micMode) {
        MicMode.STANDARD -> stringResource(R.string.audio_mic_mode_standard)
        MicMode.VOICE_CALL -> stringResource(R.string.audio_mic_mode_voice)
        MicMode.RAW -> stringResource(R.string.audio_mic_mode_raw)
    }

    SettingsSection(header = stringResource(R.string.audio_section)) {
        SettingsRow(
            title = stringResource(
                if (state is AudioSession.State.Running || state is AudioSession.State.Starting) R.string.audio_server_stop
                else R.string.audio_server_start,
            ),
            subtitle = serverSubtitle,
            icon = Icons.AutoMirrored.Filled.VolumeUp,
            iconColor = AUDIO_PURPLE,
            onClick = {
                if (state is AudioSession.State.Running || state is AudioSession.State.Starting) {
                    AudioSession.stop(context)
                } else {
                    AudioSession.start(context)
                }
            },
            showChevron = false,
        )
        SettingsSwitchRow(
            title = stringResource(R.string.audio_autostart),
            subtitle = stringResource(R.string.audio_autostart_subtitle),
            checked = settings.autostart,
            onCheckedChange = { update(settings.copy(autostart = it)) },
        )
        SettingsRow(
            title = stringResource(R.string.audio_latency),
            subtitle = latencyLabel,
            icon = Icons.Filled.Speed,
            iconColor = AUDIO_PURPLE,
            onClick = {
                val next = AudioLatency.entries[(settings.latency.ordinal + 1) % AudioLatency.entries.size]
                update(settings.copy(latency = next))
            },
            showChevron = false,
        )
        SettingsSwitchRow(
            title = stringResource(R.string.audio_mic_enabled),
            subtitle = stringResource(R.string.audio_mic_enabled_subtitle),
            checked = settings.micEnabled,
            onCheckedChange = { update(settings.copy(micEnabled = it)) },
        )
        if (settings.micEnabled) {
            SettingsRow(
                title = stringResource(R.string.audio_mic_permission),
                subtitle = stringResource(
                    if (micGranted) R.string.audio_mic_permission_granted else R.string.audio_mic_permission_missing,
                ),
                icon = Icons.Filled.Mic,
                iconColor = AUDIO_PURPLE,
                onClick = if (micGranted) null else ({ AudioMic.request(context) }),
                showChevron = false,
            )
            SettingsRow(
                title = stringResource(R.string.audio_mic_mode),
                subtitle = micModeLabel,
                icon = Icons.Filled.GraphicEq,
                iconColor = AUDIO_PURPLE,
                onClick = {
                    val next = MicMode.entries[(settings.micMode.ordinal + 1) % MicMode.entries.size]
                    update(settings.copy(micMode = next))
                },
                showChevron = false,
            )
        }
        SettingsSwitchRow(
            title = stringResource(R.string.audio_exclusive),
            subtitle = stringResource(R.string.audio_exclusive_subtitle),
            checked = settings.exclusive,
            onCheckedChange = { update(settings.copy(exclusive = it)) },
        )
        SettingsSwitchRow(
            title = stringResource(R.string.audio_debug),
            checked = settings.debugLog,
            onCheckedChange = { update(settings.copy(debugLog = it)) },
            showDivider = false,
        )
    }
}
