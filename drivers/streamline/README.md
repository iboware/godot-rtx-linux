# DLSS on Linux

Upstream reaches DLSS through NVIDIA Streamline, which only ships for Windows.
On Linux, `streamline_ngx.cpp` implements the `sl*` calls Godot makes on top of
NVIDIA NGX instead, so `dlss.cpp` and the renderer run unchanged on both.

## What works

- DLSS Super Resolution and DLAA.
- DLSS Ray Reconstruction (the path tracer's denoiser).
- Experimental 2× Frame Generation via NGX Vulkan with Ray Reconstruction.
- NVIDIA low latency via `VK_NV_low_latency2` with timeline waits and driver markers.

## Linux presentation

Set the environment before starting the game. Both options default to off.

```sh
GODOT_NGX_REFLEX=1 bin/godot.linuxbsd.editor.x86_64 --path /path/to/project --verbose
GODOT_NGX_FRAME_GENERATION=1 bin/godot.linuxbsd.editor.x86_64 --path /path/to/project --verbose
```

The second command also enables low latency. The Streamline capability list
still describes the Windows plugin interface. Check for `NV low latency: driver sleep`,
`NV latency: complete driver reports`, `NGX: DLSS-G evaluated` and
`NGX: DLSS-G generated presents` to confirm actual Linux operation. PCL, NIS,
Reflex 2 and multi-frame generation are outside this implementation.
Driver timestamps cover part of the frame pipeline. Measuring click-to-display
latency requires a separate test.

Use a single Vulkan window, SDR RGBA8 or BGRA8, a compatible NVIDIA driver and
GPU, and a swapchain supporting transfers and a second acquired image. Run
the path tracer with Ray Reconstruction so the renderer tags camera, depth
and motion vectors. An untagged frame resets history. The first tagged frame
seeds it. If an extra image isn't available in time, only the rendered frame
is presented. The driver meters the pair when `VK_NV_present_metering` is available.
The input includes the HUD, so overlays and fast camera movement can show artifacts.
Game simulation and Godot's FPS counter still advance once per rendered frame.

For validation only, set `GODOT_NGX_CAPTURE_PAIR=1` in a debug-enabled build to
save the rendered and interpolated images at evaluations 109 and 110 under
`user://`. This readback stalls rendering and should stay off during profiling.

## Building

`scons platform=linuxbsd` (x86_64, Vulkan) fetches the DLSS SDK pieces from
`github.com/NVIDIA/DLSS` at the version pinned in `misc/utility/ngx_sdk.py`,
checks each against its SHA-256, and puts them in `thirdparty/ngx/`. The SDK's
license bars shipping it on its own, so it's fetched at build time and never
committed. If the fetch fails, the build carries on without DLSS.

The build also copies the three runtime libraries into `bin/`, where NGX looks
for them.

## Shipping a game

Copy these three files next to the exported executable:

- `libnvidia-ngx-dlss.so.310.9.16` (Super Resolution)
- `libnvidia-ngx-dlssd.so.310.9.16` (Ray Reconstruction)
- `libnvidia-ngx-dlssg.so.310.9.16` (Frame Generation)

They're in `bin/` after a build. Without them, DLSS turns itself off and the
game renders without it. Players need an NVIDIA RTX GPU and a driver new enough
for this SDK; anything else starts normally, just without DLSS.

## Updating the SDK

Bump `NGX_SDK_VERSION` in `misc/utility/ngx_sdk.py`, download the new files
and replace every hash in `NGX_SDK_FILES`. Update the file names above to match.

## Changing presentation mode at runtime

Use `GODOT_NGX_RUNTIME_MODES=1` before launch to provision the swapchain for
live switching even when starting with both features off. The existing environment
flags still choose the initial mode. Call `Streamline.set_ngx_presentation_mode(mode)`
with `"off"`, `"latency"` or `"2x"`. A true return value means the request was
queued. The driver applies it at the next frame boundary and resets interpolation
history. The selection survives swapchain recreation within that process.

`Streamline.get_ngx_presentation_stats()` reports the selected mode, pending
state, swapchain availability, feature status and counters. Use the differences
between two samples of `rendered` and `generated` over the same elapsed time.
The total rate is the sum of those differences divided by elapsed seconds.
The counters track accepted Vulkan presentations. They reset when the swapchain
is recreated and do not measure display scanout. Check `available` before using them.
