# Spikes S1–S7

The plan's open questions, as programs. `minis-display test` (in a sandbox
shell, with the desktop screen open) runs them and writes
`/run/minis/display/test-report.txt`; each spike ends with a line
`VERDICT <spike> PASS|FAIL|SKIP <reason>`.

| # | Question | Program | Pass means | On failure |
|---|---|---|---|---|
| S1 | Does Turnip (KGSL) run in the PRoot guest? | `minis-spike-vk --info` | a Turnip device is created | the desktop still works on shared memory with CPU rendering; GPU acceleration stays off |
| S2 | Can the guest import host AHardwareBuffers as Vulkan images, render and show them? | `minis-spike-vk` | frames show with zero copy; a linear buffer's pixel reads back as drawn | the session uses the copy path; `Copy other GPU buffers on the CPU` keeps guest dma-bufs working |
| S3 | Do unix sockets and fd passing work through PRoot at `/run/minis/display`? | `minis-spike-shm` (first part) | 50/50 shm pools created over the socket | pass a connected fd with `WAYLAND_SOCKET` (not implemented; only needed if this fails) |
| S4 | Is the per-frame syscall path fast enough under PRoot? | `minis-spike-shm` (frame loop) | ≥ 30 fps of full-screen shm frames | lower frame rates on phones in ptrace-only fallback |
| S5 | Does SurfaceControl take a Vulkan sync_file fence? | `minis-spike-vk` | frames fenced with an exported sync_file | the guest waits on the CPU before committing (the layer and shim already do) |
| S6 | Does gralloc give a usable layout, and is linear honoured? | app: desktop settings > Run buffer checks | layout dumped per format, linear flag reported | per-device format choice |
| S7 | Does nested wlroots run with pixman and no DRM node? | `minis-display test` starts labwc nested with pixman and runs the frame loop through it | ≥ 30 fps through labwc | use Weston's wayland backend with pixman |

`minis-spike-vk --cpu` checks the host pool and the zero-copy present path
with CPU drawing, without Vulkan.

## Results so far (desktop Linux, not the phone)

Run against the host server's Linux build (`cpp/wayland/tests`, headless
platform, memfd buffers standing in for AHardwareBuffers):

- S3: PASS, round trip 8 µs median, fd passing 28 µs per pool.
- S4: PASS, 59.4 fps at 1280×720 with full-frame uploads.
- S2 (lavapipe standing in for Turnip): PASS, host buffers import, the
  read-back pixel matches; `--cpu`: 60 frames, all zero copy.
- S5: lavapipe has no sync_file export, so this only exercised the CPU-wait
  path.
- S7 (labwc 0.7 / wlroots 0.17 from Ubuntu): labwc maps and renders foot.
- vkcube through `VK_LAYER_MINIS_wsi`: 200 frames, 200 zero copy, picture correct.

None of S1, S5, S6 or the real S2 can run without the phone.
