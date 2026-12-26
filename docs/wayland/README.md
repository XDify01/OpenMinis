# Native Wayland display (Android)

The Linux desktop of OpenMinis: a real Wayland session from the Arch Linux ARM
sandbox, shown full screen in the app. It follows the plan "OpenMinis native
Wayland display plan" (Dec 26, 2026). iOS is not touched.

```
 Android app process                              PRoot guest (Arch Linux ARM)
 ┌─────────────────────────────────────┐          ┌──────────────────────────────────────┐
 │ DisplayActivity (SurfaceView, input)│          │ labwc / sway / Weston, nested         │
 │        │ JNI                         │  socket  │   WLR_BACKENDS=wayland                │
 │ libminis_wayland.so ─ host server ◄─┼──────────┼─  WAYLAND_DISPLAY=/run/minis/display/ │
 │   wl_shm copy → ANativeWindow       │          │                     wayland-host      │
 │   host buffers → SurfaceControl     │          │   ├ libminis-wlshim.so (zero copy)     │
 │ DisplaySession (background job)     │          │   ├ minis-display-helper (IME, clip,  │
 │ DisplayForegroundService            │          │   │                       scale)      │
 └─────────────────────────────────────┘          │   └ apps (foot, Xwayland, Vulkan…)     │
                                                  │       └ VK_LAYER_MINIS_wsi (opt-in)    │
                                                  └──────────────────────────────────────┘
```

## Pieces

| Piece | Where | What |
|---|---|---|
| Host server | `src/android/app/src/main/cpp/wayland/` | Own Wayland wire-protocol server in C (no libwayland/libffi on bionic). Protocol tables are generated from the XML in `protocol/xml/` by `scripts/wayland/wl_codegen.py`. Globals: wl_compositor 6, wl_subcompositor, wl_shm, zwp_linux_dmabuf_v1 3, xdg_wm_base 5 (one fullscreen toplevel per output), wl_seat 8 (pointer, keyboard, touch), wl_output 4, wp_presentation, wp_viewporter, fractional-scale, relative-pointer, pointer-constraints, xdg-decoration, tablet-v2, `minis_android_buffer_pool_v1`, `minis_display_helper_v1`. |
| Android platform | `platform_android.c`, `jni_bridge.c` | Copy path through `ANativeWindow_lock` (API 26+); zero copy with AHardwareBuffer + ASurfaceTransaction (API 29+, loaded with dlsym) and acquire/release fences; AHB handle parsing (`AHardwareBuffer_sendHandleToUnixSocket`, qcom gralloc header) to hand buffers out as dma-bufs. |
| Linux test harness | `cpp/wayland/tests/`, `platform_headless.c` | The same server on desktop Linux with a headless platform (ASan/UBSan build) for running real clients: `wayland-info`, `weston-simple-shm`, nested labwc, foot, vkcube. |
| Kotlin side | `app/.../display/` | `WaylandHost` (JNI), `DisplayActivity` (SurfaceView, Choreographer frame clock, toolbar, settings, external display), `DisplayInputController` + `TrackpadGestures` + `KeyMapper`, `DisplaySurfaceView` (IME), `DisplaySession` (socket dir, `session.env`, compositor as a background job), `DisplayForegroundService`, `DisplaySettings`. |
| Host CLI | `sandbox/offload/DisplayCtlOffloadHandler.kt` | `minis-display-ctl status|host|start|stop|open|logs|stats|keymap`, reached from the guest through native offload. |
| Guest script | `assets/default_mount/usr/local/bin/minis-display` | `setup`, `run` (the session the app starts), `env`, `test`, `keymap`, `build-gpu`, and passthroughs to the host CLI. |
| Guest sources | `assets/default_mount/usr/local/share/minis-display/` | Built inside the sandbox by `minis-display setup` with gcc: the helper, the wlroots shim, the Vulkan layer, the spike programs; compositor presets; the Turnip build script and PKGBUILD. |

The host directory `<filesDir>/display/` is bound into the guest at
`/run/minis/display` (socket `wayland-host`, `session.env`, `keymap.xkb`, the
test report). The guest compositor's own socket is `/run/minis/xdg/wayland-1`.

## Frames

1. **wl_shm (one copy).** Works with stock packages: the nested compositor
   renders with pixman, the host copies the damaged region into the
   SurfaceView's buffer. Window geometry is the guest buffer size, so
   SurfaceFlinger scales when the render resolution is below 100 %.
2. **Zero copy for the composited frame.** The host allocates
   AHardwareBuffers and hands them out as dma-bufs through
   `minis_android_buffer_pool_v1`. Instead of the wlroots patch in the plan,
   `libminis-wlshim.so` (LD_PRELOAD) replaces two public wlroots entry points:
   `wlr_renderer_autocreate` (a GLES2 renderer on a surfaceless EGL display,
   Zink on Turnip) and `wlr_allocator_autocreate` (an allocator taking pool
   buffers). The wayland backend passes them back as linux-dmabuf buffers; the
   host recognises its own buffers by dma-buf identity and puts them on screen
   with SurfaceControl. If anything fails, the shim falls back to the stock
   functions, and `minis-display run` falls back to shared memory when a
   zero-copy start fails.
3. **Client zero copy (experimental, off by default).** The shim also gives
   clients a linux-dmabuf global on the surfaceless renderer, and
   `VK_LAYER_MINIS_wsi` makes Vulkan swapchains out of pool buffers. A
   fullscreen Vulkan window can then reach the screen with no copy at all.
   Instead of patching Mesa's WSI, this is a Vulkan layer.
4. **Fallback** when the host cannot use a guest dma-buf: map it and copy on
   the CPU (`Copy other GPU buffers on the CPU`, on by default).

## Settings (desktop screen > settings)

| Setting | Default | Effect |
|---|---|---|
| Compositor | labwc | labwc, sway or Weston (Weston: shared memory only) |
| Render resolution | 100 % | 75 / 50 % render smaller, Android scales up |
| Desktop scale | auto | 3/4 of the screen density in quarter steps |
| Trackpad mode | off | touch as a laptop touchpad instead of direct touch |
| GPU acceleration | on | Turnip (when installed) + Zink in the session |
| Zero-copy buffers | on | offer the host buffer pool and linux-dmabuf |
| Zero copy for the compositor | on | run labwc/sway through the shim |
| Zero copy for Vulkan apps | off | load `VK_LAYER_MINIS_wsi` for apps |
| Copy other GPU buffers on the CPU | on | the dma-buf fallback |
| Linear buffers only | on | ask gralloc for linear layout (off allows UBWC) |
| Swap red and blue while copying | off | for phones whose BGRA window format fails |
| Use an external display | on | second output on a Presentation display (milestone 7) |
| Keep the screen on | on | |
| Debug logging | off | verbose host log, compositor `-d` |
| Run buffer checks | | spike S6: allocates AHBs and logs their layout |

## Turnip

Arch Linux ARM's Mesa builds Turnip for the msm kernel driver; Android phones
have KGSL. `minis-display build-gpu` builds only Mesa's Vulkan driver with
`-Dfreedreno-kmds=kgsl` into `/opt/minis-turnip` on the phone, and the system
Mesa's Zink runs OpenGL on it. `packaging/vulkan-freedreno-kgsl/PKGBUILD`
builds the same as a package that sits beside the system Mesa. Nothing is
published; see [phone-test-checklist.md](phone-test-checklist.md).

## Not done

- Multi-window mode (each guest window an Android window): optional in the plan, not started.
- Audio is its own piece: [../audio/README.md](../audio/README.md) (PipeWire in the
  sandbox, bridged to AAudio). The desktop session starts it, and apps inside
  the desktop get sound by default.
- Strings are English only (no translations yet).
- Turnip's dma-buf export on KGSL (plan stage 3's first idea) is not needed by
  the layer approach, which imports host buffers instead.

See [spikes.md](spikes.md) for the checks and what each result means.
