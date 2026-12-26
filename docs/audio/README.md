# Sound and microphone for the sandbox (Android)

Linux apps in the Arch Linux ARM sandbox get sound and a microphone through
a normal PipeWire setup. The only devices in it are two nodes that the
bridge adds, **Android speaker** and **Android microphone**; their audio
goes over a unix socket to the app, which plays it with AAudio on whatever
Android routes to (speaker, wired or USB headphones, Bluetooth) and records
the phone's microphone. iOS is not touched.

```
 PRoot guest (Arch Linux ARM)                                   Android app process
 ┌───────────────────────────────────────────────────┐          ┌──────────────────────────────┐
 │ apps: PulseAudio / PipeWire / ALSA / JACK clients  │          │                              │
 │   └ pipewire-pulse, pipewire-alsa                  │          │ libminis_audio.so            │
 │ pipewire + wireplumber (timer-driven graph, 48 kHz)│  socket  │   ring + clock steering      │
 │   ├ "Android speaker"    (Audio/Sink, stereo) ─────┼──────────┼─► AAudio output (low latency)│
 │   └ "Android microphone" (Audio/Source, mono) ◄────┼──────────┼── AAudio input (on demand)   │
 │      both from minis-audio-bridge                  │ /run/    │ AudioHost / AudioSession     │
 │                                                    │ minis/   │ AudioForegroundService       │
 └───────────────────────────────────────────────────┘ audio/pcm└──────────────────────────────┘
```

## Pieces

| Piece | Where | What |
|---|---|---|
| Audio host | `src/android/app/src/main/cpp/audio/` | C library behind JNI: listens on `<filesDir>/audio/pcm` (SOCK_SEQPACKET), plays the guest's PCM through an AAudio output stream, opens an AAudio input stream while the guest records. Reopens a stream that dies (route change, Bluetooth gone). |
| Protocol | `cpp/audio/minis_audio_proto.h` | Hello / ack, start and stop of each direction, PCM packets, status. Same file in the guest sources. |
| Jitter buffer | `cpp/audio/mau_ring.h` | Lock-free ring plus a reader that resamples by up to ±0.5 % to hold the fill at a target, because the guest graph runs on `CLOCK_MONOTONIC` and the phone's audio on its own crystal. Also does plain rate conversion when a device refuses 48 kHz. Used at both ends. |
| Kotlin side | `app/.../audio/` | `AudioHost` (JNI, events), `AudioSession` (socket directory, `audio.env`, the guest server as a background job, start with the sandbox), `AudioMic` (RECORD_AUDIO on first recording), `AudioForegroundService`, `AudioSettings`. Settings: Sandbox settings > Linux audio. |
| Host CLI | `sandbox/offload/AudioCtlOffloadHandler.kt` | `minis-audio-ctl status|start|stop|host|mic|logs|stats`, reached from the guest through native offload. |
| Guest script | `assets/default_mount/usr/local/bin/minis-audio` | `setup`, `start`, `stop`, `restart`, `status`, `logs`, `test`, `mic`, `env`, and `run` (the server the app starts). |
| Guest sources | `assets/default_mount/usr/local/share/minis-audio/` | `bridge/minis-audio-bridge.c` (the PipeWire client) and `minis-audio-tool.c` (tone and level check for `minis-audio test`), built in the sandbox by `minis-audio setup`; PipeWire, pipewire-pulse and WirePlumber config drop-ins. |

The host directory `<filesDir>/audio/` is bound into the guest at
`/run/minis/audio` (socket `pcm`, `audio.env`). PipeWire's own sockets are
in `/run/minis/xdg` (`pipewire-0`, `pulse/native`), the same runtime
directory the desktop uses.

## Where it works

Everywhere in the sandbox, not only in the desktop: PRootKernel puts
`PIPEWIRE_RUNTIME_DIR=/run/minis/xdg` and
`PULSE_SERVER=unix:/run/minis/xdg/pulse/native` into every sandbox process
(terminals, agent shells, the desktop session), and `/etc/profile.d/minis.sh`
repeats them for login shells. `mpv song.flac` in a terminal plays on the
phone as soon as the sound server runs.

The sound server is one app-owned background job (`minis-audio run`, job
session `__audio__`), separate from the desktop, so it keeps running when
the desktop stops and chats' Stop buttons never touch it. It starts:

- with the sandbox, once `minis-audio setup` has run ("Start with the
  sandbox", on by default);
- with the desktop: `minis-display run` asks for it, and `minis-display
  setup` also runs `minis-audio setup`;
- by hand: `minis-audio start`, or the Linux audio section in the app.

The first start installs `pipewire pipewire-pulse pipewire-alsa wireplumber
libpulse` (plus `gcc make pkgconf` to build the bridge) if `minis-audio
setup` has not run, so it needs a network connection once.

## Latency

| Setting | Guest period | Extra buffer | AAudio buffer | Rough total |
|---|---|---|---|---|
| Low | 256 frames (5.3 ms) | 5 ms | 2 bursts | about 35 ms |
| Normal (default) | 512 frames (10.7 ms) | 10 ms | 2 bursts | about 50 ms |
| Safe | 1024 frames (21 ms) | 30 ms | 4 bursts | about 105 ms |

The totals count one period inside PipeWire, the app's playback buffer
(target: 1.5 periods + 2 device bursts + the extra buffer) and the AAudio
buffer, for a typical 192-frame burst; `minis-audio-ctl stats` shows the real numbers (`latency_ms`,
`underruns`, `adjust_ppm`). Bluetooth adds its own 100-250 ms on top, as for
any Android app. "Exclusive output" asks AAudio for an MMAP stream (lower
latency, other apps silent meanwhile).

## Microphone

The microphone node exists from the start, but the app opens the phone's
microphone only while something in the guest records (the node is running),
so Android's microphone indicator shows only then. The first time, Android
asks for RECORD_AUDIO (through the same permission flow the agent's offload
commands use); until it is allowed the guest records silence, and a refusal
leaves a notification that opens the app's Android settings.
`minis-audio mic` asks on demand. Processing: Standard, Voice call (echo
cancellation and noise suppression) or Raw.

Android 11+ only lets an app record in the background if its foreground
service had the microphone type when it started while the app was on
screen. `AudioForegroundService` adds that type when a recording starts; a
recording that starts while OpenMinis is in the background gets silence
from Android until the app is opened once.

## Things Android decides

- **Route**: speaker, headphones and Bluetooth follow Android. A route
  change ends the AAudio stream; the host reopens it on the new device
  (about 200 ms of silence).
- **Volume**: the phone's media volume, then the guest's own (`wpctl`,
  `pactl`, pavucontrol).
- **Background**: while sound plays, `AudioForegroundService` keeps the app
  alive (notification "Linux audio", with a Stop button for the server).
- **Audio focus**: not requested; guest sound mixes with other apps.

## Testing on a computer

`cpp/audio/tests/run-tests.sh` runs the jitter-buffer simulation and builds
the host with a fake clocked device. `cpp/audio/tests/run-e2e.sh` runs the
real guest side (PipeWire 1.6.12, WirePlumber 0.5.21 from Arch Linux ARM)
against that host: a late app, the microphone permission flow, an output
reopen and the low latency setting. On the development machine the guest
was the Arch Linux ARM aarch64 tarball in a chroot through qemu-user
(binfmt), with `/tmp/minis-test` bound at `/run/minis`.

## Not done

- Audio focus and media buttons (pausing guest players on a call or from a
  headset button).
- More than stereo out and mono in.
- JACK clients need `pacman -S pipewire-jack` (it replaces jack2).
- Strings are English only.

See [phone-test-checklist.md](phone-test-checklist.md) for the checks on a phone.
