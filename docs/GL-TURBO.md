# Measuring Wyvern and testing GL Turbo

Use the Measure procedure in [the tester kit](../tester-kit/README.txt).
The renderer and all switches take effect on restart. A fresh install keeps
Normal GL, Boost on and Measure off. Measurement is opt-in from the menu
and adds no hooks, GL calls or waits while off. Every
GL Turbo feature defaults off, including its FPS cap. GL Turbo keeps the
game output native. Boost can still supply performance hints. Its legacy
resize hook and default 60 FPS cap do not override Turbo settings.

## What the log means

- Frame intervals use a monotonic clock at GL flip or successful Vulkan
  present. The window ends at the latest frame and holds up to 60 seconds
  or 15,360 intervals. Gaps over two seconds start a new window. FPS is
  frames divided by elapsed time. The 1% low is the reciprocal mean of
  the slowest 1% of intervals, rounding the interval count up.
- Main samples thread CPU time between calls to FrameBuilder endFrame on
  the producer thread. Submit samples thread CPU time inside renderer slot
  51. Sleeping, pacing and blocked waits do not consume thread CPU time.
  Neither measure includes work on other worker threads. Producer thread
  identity and frequency need checking against a trace on each phone.
- GL uses an asynchronous ring of EXT elapsed time queries around submit.
  Disjoint samples are dropped. Missing or failed timers fall back to
  nonblocking sync polls. Vulkan timestamps bracket the command buffer
  and are read after the existing reuse fence, with valid-bit masking and
  timestampPeriod conversion. Missing timestamps use the normal submit
  fence. Fence estimates include CPU, queue and polling delay and can
  overstate GPU cost. GPU results arrive late and are averaged by arrival.
- Classification needs at least 30 intervals and half as many samples of
  each clock. The larger CPU average is compared to GPU time. A side must
  be over 20% slower and occupy at least 65% of the mean interval to be
  called bound. Balanced includes pacing, waiting and ambiguous cases.
  Repeat with the cap off and change only scale to cross-check the result.
- Thermal severity and headroom are the latest AThermal readings. Battery
  temperature comes from Android's sticky battery broadcast. Distance is
  the saved gfx_viewdistance divided by 16 when a nearby game options file
  is readable. Neither field measures live GPU temperature or loaded chunks.
  Missing data is shown as n/a.

## Scope of world rendering

The build gate and signature scan verify the 1.26.70.3 GL imports and
viewport call. The viewport shim checks the return address and validates
the caller's View pointer against the current frame before inspecting it.
The eligible case is a fullscreen perspective backbuffer view with color
and depth clears, no view scissor and no MSAA. Other targets pass through.
A private RGBA8 texture and depth/stencil buffer keep irreversible QCOM
texture flags out of game resources. The world resolves on a view or
framebuffer change or at submit end. Overlay draws continue at native size.
Depth/stencil invalidation skips the attachments marked for game discard.
The API cannot establish whether a later shader needs the previous depth
contents. Verify overlays and effects before enabling this optimization.

The [shader notices](../third_party/NOTICE.txt) identify the two upstream
revisions. Adreno uses SGSR 1. Mali and Immortalis execute Arm ASR's
five-tap spatial stage in new-sample mode. This is not temporal ASR.
Other GPUs and failed vendor shaders use a linear blit. Check the exported
log for the matched pass, actual filter, scale and any fallback warnings.

The heat switch reuses the Boost ladder, reducing scale in five-point
steps and the cap through 60, 45 and 30 FPS where applicable. Off stays
uncapped. Recovery needs sustained low thermal pressure. Display mode
samples the Android display refresh rate and remains uncapped if unreadable.
Without world upscaling the heat ladder starts at native size and uses
bilinear filtering if it needs to reduce scale.

## Local checks

Run from the project root with NDK pointing to r28c.

- Run scripts/test.sh and scripts/sigscan.sh, then python3 tools/boost/sigscan.py.
- Run bash scripts/test_gl.sh with Mesa EGL and GLES installed. It forces
  each filter on a synthetic frame and repeats without the timer extension.
- Run src/vk/scripts/build_host_test.sh with the existing glslang source
  cache and optional WYVERN_SHADER_CORPUS CMake argument per the Vulkan docs.
- Run scripts/build.sh, cmake --build scripts/.build --target wyvern_vk_selftest
  and python3 tests/check_release.py.

Host tests cannot validate the Android hook chain, live world matching,
thermal behavior, battery or options access, display pacing, driver support,
QCOM foveation or gains on real devices.
