# Phone checks for the sandbox audio

Nothing here has run on a phone yet. The desktop checks (PipeWire 1.6.12 in
an Arch Linux ARM root against the audio host with a fake device) passed;
see [README.md](README.md#testing-on-a-computer). Run these on the Snapdragon
8 Gen 3 and 8 Gen 2 phones and keep the logs listed at the end.

## 0. Install

1. Build and install the APK as usual. In a terminal: `minis-audio setup`
   (installs PipeWire and builds the bridge, a few minutes).
   - Pass: ends with "setup done".
2. `minis-audio start`, then `minis-audio status`.
   - Pass: `"server": "running"`, `"bridge_connected": true`, and running
     `pipewire`, `wireplumber`, `pipewire-pulse`, `minis-audio-bri` lines.
3. `wpctl status`
   - Pass: Sinks shows `* Android speaker`, Sources `* Android microphone`.

## 1. Playback

1. `minis-audio test` with the phone's speaker.
   - Pass: a 2 s 440 Hz tone, clean (no crackle, no gaps), "playback: ok".
2. Play music for a minute: `pacman -S mpv` then `mpv some.flac` (or
   `paplay`, `aplay -D default file.wav`, `pw-play file.wav`).
   - Pass: no crackles; `minis-audio-ctl stats` shows `"underruns": 0` and
     `play_drops` 0, `adjust_ppm` within a few hundred.
3. Phone volume keys while playing.
   - Pass: volume changes (media stream).
4. `pactl set-sink-volume @DEFAULT_SINK@ 50%`, then 100 %.
   - Pass: guest volume works on top of the phone's.

## 2. Latency

1. Sandbox settings > Linux audio > Latency: Low, Normal, Safe; for each,
   `minis-audio-ctl stats`, then play music.
   - Record `latency_ms`, `out_burst`, `out_mmap`, underruns per setting.
   - Pass: Normal plays clean; note whether Low crackles on each phone.
2. Rough round trip: in the desktop, `pacman -S audacity` (or any app with
   a click track); tap and listen. Optional.
3. "Exclusive output" on: `out_mmap` should become true on both phones.
   - Pass: still clean; other apps' sound stops while it plays (expected).

## 3. Microphone

1. Fresh install (or revoke the microphone permission), then
   `minis-audio test`.
   - Pass: Android asks for the microphone during the recording step (with
     OpenMinis on screen). After allowing, rerun: `rms_dbfs` well above
     -120 while you speak, `frequency_hz` plausible.
2. Deny the permission once.
   - Pass: the recording gets silence (rms near -120 dBFS), the
     notification "Linux apps record silence" appears and opens the app's
     Android settings; `minis-audio mic` asks again.
3. Microphone processing: Standard, Voice call, Raw, while recording
   `parecord --device=minis_mic rec.wav`.
   - Pass: each records; Voice call sounds processed (echo cancelled).
4. While nothing records, check Android's microphone indicator.
   - Pass: the green microphone dot is off; it lights only while recording.

## 4. Background and screen off

1. Start music in a terminal, leave OpenMinis (Home), then turn the screen
   off for two minutes.
   - Pass: music continues; notification "Linux audio – A Linux app is
     playing sound" with Stop is present while playing and goes away about
     20 s after the music ends.
2. Start a recording with OpenMinis on screen, then leave the app.
   - Pass: the recording keeps real sound (notification says the
     microphone is in use).
3. Start a recording while OpenMinis is already in the background (for
   example from an agent task).
   - Expected on Android 11+: silence until OpenMinis is opened (Android's
     rule for background microphone use). Note what happens.

## 5. Routes and Bluetooth

1. Plug in wired/USB-C headphones while music plays, then unplug.
   - Pass: sound moves to the headphones and back within about a second;
     `out_errors` counts the reopen; music keeps going.
2. Connect Bluetooth headphones while music plays; disconnect.
   - Pass: as above. Note the extra delay (Bluetooth adds 100-250 ms).
3. Bluetooth headset microphone during a recording (Voice call mode).
   - Note whether Android routes the headset mic (it may need a call-style
     route; report what happens).
4. Phone call or another app taking audio focus while music plays.
   - Expected: guest sound keeps playing under the call (no audio focus
     handling yet). Note it.

## 6. Desktop and lifecycle

1. Start the Linux desktop (it starts the sound server if it is not
   running). Play a YouTube video in Firefox, or `mpv` in foot.
   - Pass: sound; `pavucontrol` (if installed) shows the Android devices.
2. Stop the desktop; in a terminal `paplay` still works.
3. Stop OpenMinis from Android's recent apps while music plays, reopen.
   - Pass: with "Start with the sandbox" on, the server comes back by itself
     when the sandbox boots; `minis-audio status` shows it running.
4. "Stop sound server" in the notification.
   - Pass: the server stops (`minis-audio status` says stopped); `minis-audio
     start` brings it back.
5. Change Latency while music plays.
   - Pass: the server restarts (a short break), then plays at the new
     setting.

## Logs to collect

- `minis-audio status` and `minis-audio-ctl stats` (JSON) after each section.
- `minis-audio logs` (the server's own output in the app).
- The guest logs in `/var/log/minis-audio/`: `pipewire.log`,
  `wireplumber.log`, `pipewire-pulse.log`, `bridge.log`, `build.log`. For a
  problem, turn on Linux audio > Debug logging first (verbose PipeWire and
  bridge statistics every 30 s), restart the server, and reproduce.
- Android: `adb logcat -s MinisAudio AudioHost AudioMic AudioSession AudioFgs AAudio AudioFlinger`
  (the native host logs as `MinisAudio`).
- `wpctl status` and `pactl info` from the guest.
