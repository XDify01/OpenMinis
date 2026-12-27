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

If it does not start, the screen shows the script's own last message.
`minis-display logs` in a terminal prints the output of the last start
followed by `/var/log/minis-display/session.log` (the script's messages,
written even when the app saw nothing), `compositor.log` and `helper.log`.

Check that a plain terminal sees the app's directories: with the desktop
screen open, `ls -la /run/minis/display /run/minis/audio` should list
`wayland-host` and `session.env`, and `pcm` and `audio.env` once sound is
set up. `touch /dev/shm/x && rm /dev/shm/x` should work too: wlroots needs a
writable /dev/shm, which Android does not have, so the app binds one.

## 3a. A terminal next to the desktop

- Inside the desktop: the foot window that labwc opens at start (or the
  menu's Terminal, or Ctrl+Alt+T with a keyboard).
- The app's terminal: the toolbar's terminal button (or "Open terminal"
  under Start desktop). The desktop is now a separate window in Recents, so
  you can put the two side by side with split screen; if your launcher does
  not split on its own, a hint says how.
- [ ] Terminal button with the screen already split: the terminal opens in the other half
- [ ] Terminal button from full screen: terminal opens (in split or on top); Recents shows the desktop as its own window
- [ ] In split screen, the desktop keeps drawing while you type in the terminal, and resizes when you move the divider
- [ ] Back from the desktop returns to the app

## 4. What to try

- [ ] Typing in foot with the Android keyboard (toolbar Keyboard button), including Enter and Backspace
- [ ] A hardware keyboard, if you have one (shortcuts: Ctrl+Alt+T terminal, Alt+F4 close)
- [ ] The picture fills the screen without being squashed (text looks normal); rotate and it follows
- [ ] Direct touch: a tap lands under the finger (e.g. on foot's title bar buttons), drag a window by its title; no cursor is shown in this mode
- [ ] Direct touch: a tap on the empty desktop does nothing; a long press there opens the desktop menu
- [ ] Trackpad mode (toolbar): a cursor shows and follows the finger; move, tap, two-finger tap (menu on the desktop), two-finger scroll, tap-and-drag, long press
- [ ] Mouse (USB/Bluetooth) and pointer capture in a game or Blender, if available
- [ ] Stylus pressure in a drawing app (e.g. `pacman -S xournalpp`)
- [ ] Copy in foot → paste in an Android app, and the other way
- [ ] Rotate the phone; leave the app and come back; turn the screen off and on
- [ ] Settings: render resolution 75 %, desktop scale, switch to sway, then Weston
- [ ] Xwayland: `pacman -S xorg-xeyes`, run `xeyes`
- [ ] With Turnip built: `vkcube` from the desktop menu; `glxgears`/`es2gears` (`pacman -S mesa-utils`)
- [ ] `minis-display vkcheck` in a terminal inside the desktop (see below)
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

## When a Vulkan app crashes

`minis-display vkcheck`, with the desktop running, runs vkcube for 120
frames in each way it can present and prints which work:

- `default`: the driver shares its image with the compositor (dma-buf).
- `bgra`: the default way with Mesa's `vk_wsi_force_bgra8_unorm_first=true`,
  so apps pick the 8-bit BGRA format first; vkcube otherwise takes the
  64-bit float format (`R16G16B16A16_SFLOAT`) that labwc offers.
- `linear`: the same without compressed tiling.
- `layer`: OpenMinis' own Vulkan layer (`MINIS_VK_WSI=1`): the swapchain
  images are Android hardware buffers handed to the compositor as dma-bufs,
  with no copy and none of Mesa's Wayland present code. Its log lines start
  with `minis-vk-wsi:` and say whether it took the swapchain. On Wayland
  surfaces it lists only the 8-bit RGBA/BGRA formats it can hold.
- `sw`: Mesa copies each finished frame with the CPU into shared memory for
  the compositor; the GPU still renders, only the hand-over is slower.

With the KGSL Turnip, Mesa's Wayland code presents through a CPU copy in
every way; `default` and `linear` crash inside it with Mesa 26.3
(`wsi_create_buffer_blit_context` / `wsi_create_cpu_linear_image_mem`).

The first way that works is saved in `/var/lib/minis-display/vk-wsi.env`
(nothing is saved when the default works) and desktop apps use it from the
next desktop start. The menu's vkcube (`minis-display vkcube`) does the same
on its own: if vkcube crashes, it retries the `sw` way and keeps it when that
works. To go back, delete `/var/lib/minis-display/vk-wsi.env`.

Each crash is described in `/var/log/minis-display/vkcheck.log`: the
signal, the faulting address, the memory it falls in (a line of
`/proc/self/maps`: a dma-buf, `/dev/kgsl-3d0`, a `/dev/shm` file...), the
program counter (`pc`), the return address (`lr`, the function that made
the bad call) and the frame-pointer chain, each as `library + offset`.
When `pc` is in no mapping the program jumped through a bad function
pointer, and the `lr` line names the caller. With binutils installed
(`pacman -S binutils`) vkcheck adds the function name to each of those
lines. Turnip built with `build-turnip.sh --debug` also gives the source
line with `addr2line -f -e /opt/minis-turnip/lib/libvulkan_freedreno.so 0xOFFSET`.
The paths in the report are Android's (`/data/data/.../archlinuxarm-rootfs/...`);
inside the sandbox the same file is the part from `/opt` or `/usr` on.

For more detail on one way, run it by hand in foot on the desktop:

```
eval "$(minis-display env)"
unset MESA_VK_WSI_DEBUG           # the GPU way, not the saved CPU copy
MESA_VK_WSI_DEBUG=linear LD_PRELOAD=/usr/local/lib/minis-display/libminis-crashtrace.so vkcube --wsi wayland
TU_DEBUG=startup vkcube --wsi wayland           # Turnip's start-up messages
WAYLAND_DEBUG=client vkcube --wsi wayland 2>&1 | tail -40   # the last Wayland messages before the crash
pacman -S --needed gdb && gdb -batch -ex run -ex bt -ex 'info registers pc x30' -ex 'info sharedlibrary' --args vkcube --wsi wayland --c 60
```

(An older vkcube without `--wsi` is called `vkcube-wayland`.)


## When the desktop flickers or goes black

`minis-display-ctl stats` prints three lines per screen:

- frames shown through the zero-copy layer, frames copied into the window,
  dropped frames, and how often the picture moved between the two;
- frames the desktop sent, frames Android refused, the size of the last frame
  shown and how many window changes (resize, keyboard, split screen) there
  were, and "waiting for the first frame" while the overlay should be up;
- the Android layer: shown, hidden or not made yet, the frame size against the
  window size, how many layers were made, and how many frames were sent to
  Android against how many Android took.

Run it twice a few seconds apart while the screen is wrong, typing in the
terminal in between so the desktop draws. If "frames sent by the desktop"
stays put, the desktop stopped drawing; if it climbs but "taken by Android"
falls behind "sent to Android", Android is not showing the frames; if
"refused by Android" climbs, the app could not make its layer.

Each resize, keyboard or split-screen change moves the desktop to a new
Android layer and takes the old one off screen with the first new frame.

The flicker that comes and goes with none of these counters moving is inside
the desktop's own buffers: labwc redraws only what changed and trusts the
rest of a buffer to still hold an older frame, and on the phone some buffers
come back black (the black frame with only the mouse arrow). The zero-copy
shim therefore has labwc draw the whole screen on every frame that changes;
`grep minis-wlshim /var/log/minis-display/compositor.log` shows "whole output
drawn on every frame that changes" and "frames finish on the GPU before they
are sent". To compare with the old behaviour:

```
touch /var/lib/minis-display/partial-redraw   # then stop and start the desktop
rm /var/lib/minis-display/partial-redraw      # back to full redraws
```

If it still flickers with full redraws, the GPU's drawing does not reach the
buffer in time; turn off **Linear buffers only** in the desktop settings and
try again, and send the stats and the `minis-wlshim` lines.

### Capturing a start that flickers

The flicker shows on some desktop starts and lasts until the desktop is
stopped. `minis-display buffers` lists every buffer the desktop draws into
(size, when it was made, how often it was shown, which one is on screen) and
saves a small picture of what each holds now. Run it on a start that
flickers and again on one that does not:

```
minis-display buffers | tee /tmp/buffers.txt
mkdir -p /var/minis/shared/flicker && cp /run/minis/display/buffers/* /var/minis/shared/flicker/
grep minis-wlshim /var/log/minis-display/compositor.log | tail -40 >> /var/minis/shared/flicker/buffers.txt
ls /var/minis/shared/flicker/                        # buffer numbers keep counting up across starts
minis-open /var/minis/shared/flicker/buffer-10.png  # use a number from the list above
```

On the first capture from a start that flickered, one buffer was still the
1280x720 one labwc makes before its first resize, and labwc kept sending
frames of that size between its 1080x2340 frames (the black flash on each
key press). The host keeps up to 4 such frames in a row off the screen and
asks labwc for the right size again; `minis-display stats` counts them as
"old-size frames kept off the screen", with the last size seen and the size
asked for. `buffers.txt` ends each screen's part with its last 48 frames:
which buffer, its size, the size asked for, and whether it was shown (s),
kept off (k) or not shown (r).

To see why labwc draws at another size, turn on **Debug logging** in the
desktop settings, start the desktop, type until it misbehaves, then:

```
minis-display buffers > /var/minis/shared/flicker/buffers.txt
grep -E 'mode|scale|swapchain|empty buffer|Output|output' /var/log/minis-display/compositor.log | tail -80 > /var/minis/shared/flicker/labwc.txt
```

If the compositor crashes, the report is in compositor.log: the lines
starting with `crashtrace:` (function names need `pacman -S binutils`).

To find which part of the desktop causes it, one at a time:

```
pkill minis-display-helper                  # keyboard text, clipboard and scale helper
rm /var/lib/minis-display/vk-wsi.env        # then stop and start the desktop
echo "v2 0" > /var/lib/minis-display/zero-copy.failed   # then restart: shared memory only
```

Delete `/var/lib/minis-display/zero-copy.failed` to go back to zero copy.
