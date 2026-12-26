# Phone test checklist

For the first run on a phone (Snapdragon 8 Gen 2 / 8 Gen 3). Everything here
happens on your own phone; nothing is downloaded from or uploaded to a place
of ours.

## 1. Build and install

1. Merge the Wayland display PR into `main` (one PR, nothing else needs to go first).
2. Build the APK as usual (`BUILDING.md`) and install it. The native library
   `libminis_wayland.so` is part of the normal CMake build.
3. Open the app once so the sandbox boots: that copies the new guest files
   (`minis-display`, the helper sources, presets) into the rootfs.

## 2. Guest packages (in a sandbox terminal)

```
minis-display setup
```

Installs labwc, foot, fonts, Xwayland, wl-clipboard, wlroots0.20, Mesa,
Vulkan headers/loader and the build tools from the Arch Linux ARM mirrors
(a few hundred MB), then builds the helper, shim, Vulkan layer and spike
programs. Build logs: `/var/log/minis-display/build-*.log`.

Optional, for the GPU (long, tens of minutes, ~2 GB while building):

```
minis-display build-gpu
```

Builds Turnip for KGSL into `/opt/minis-turnip` from the Mesa 26.3.3 source
tarball (downloaded from archive.mesa3d.org on the phone). Without it the
desktop runs with CPU rendering and shared memory.

## 3. First start

1. Rootfs management screen > Linux desktop > Open the Linux desktop.
2. Tap Start desktop. The first start runs `setup` if you skipped step 2.
3. Expect labwc with a dark background and a foot terminal. Tap the
   background for the menu.

If it does not start: `minis-display logs` in a terminal, and
`/var/log/minis-display/compositor.log`.

## 4. What to try

- [ ] Typing in foot with the Android keyboard (toolbar Keyboard button), including Enter and Backspace
- [ ] A hardware keyboard, if you have one (shortcuts: Ctrl+Alt+T terminal, Alt+F4 close)
- [ ] Direct touch: tap, drag a window by its title
- [ ] Trackpad mode (toolbar): move, tap, two-finger tap, two-finger scroll, tap-and-drag, long press
- [ ] Mouse (USB/Bluetooth) and pointer capture in a game or Blender, if available
- [ ] Stylus pressure in a drawing app (e.g. `pacman -S xournalpp`)
- [ ] Copy in foot → paste in an Android app, and the other way
- [ ] Rotate the phone; leave the app and come back; turn the screen off and on
- [ ] Settings: render resolution 75 %, desktop scale, switch to sway, then Weston
- [ ] Xwayland: `pacman -S xorg-xeyes`, run `xeyes`
- [ ] With Turnip built: `vkcube` from the desktop menu; `glxgears`/`es2gears` (`pacman -S mesa-utils`)
- [ ] Zero copy for Vulkan apps on, restart the desktop, run `vkcube` fullscreen
- [ ] A USB-C monitor (external display setting)
- [ ] Desktop settings > Run buffer checks (spike S6)

## 5. The spike test

With the desktop screen open and visible:

```
minis-display test
```

Prints a summary of `VERDICT` lines and writes `/run/minis/display/test-report.txt`.

## 6. Logs to send back

- `cat /run/minis/display/test-report.txt`
- `cat /run/minis/display/mode` (zero-copy or shm)
- `/var/log/minis-display/compositor.log`, `helper.log`, `build-*.log`
- `minis-display status`
- Android log, tag `MinisWayland`, from a computer: `adb logcat -s MinisWayland:V` while starting the desktop
  (and after `minis-display stats` for frame counters)
- If zero copy failed once, `/var/lib/minis-display/zero-copy.failed` exists; delete it to try again.
