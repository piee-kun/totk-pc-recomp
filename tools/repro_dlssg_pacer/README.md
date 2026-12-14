# Streamline Vulkan pacer synchronization reproduction

Standalone Windows Vulkan clear-and-present application. No game executable, ROM,
renderer, textures, temporal inputs, or shader compilation is needed. DLSS-G is
explicitly **Off** throughout; the failing case leaves its swapchain hooks loaded.
This reproduces the presentation blocker, not frame generation.

Related: https://github.com/NVIDIA-RTX/Streamline/issues/112 (NVIDIA nvbug 5482287).

## Build and run

Requires matching official Streamline headers/runtime, Vulkan headers/import library,
Khronos validation layer, and MinGW LLVM with static libc++ libraries. `Dependencies`
contains `include/vulkan` and `lib/libvulkan-1.a`; `Toolchain` contains `bin/clang++.exe`.
Use absolute dependency paths. The script copies NVIDIA DLLs unchanged and records
their SHA-256 hashes and file versions. It verifies the interposer's NVIDIA signature.

```powershell
./build.ps1 -Toolchain C:/path/to/llvm `
  -Dependencies C:/path/to/deps `
  -StreamlineSdk C:/path/to/Streamline `
  -StreamlineRuntime C:/path/to/official/runtime `
  -ValidationDirectory C:/path/to/validation-layer `
  -OutputDirectory C:/path/to/repro-output -Run
```

Default cases, with synchronization validation enabled:

| Case | Executable arguments | Expected on affected runtime |
|---|---|---|
| stress-native | `--native --mailbox --stress` | Exit 0, no validation errors |
| stress-mailbox | `--mailbox --stress` | Exit 1, pacer semaphore error |
| stress-unloaded | `--unloaded --mailbox --stress` | Exit 0, no validation errors |

Each case presents 300 clear-color frames, resizes halfway through, drains GPU work,
destroys the swapchain, shuts down Streamline, and destroys Vulkan objects. Application
submission uses an acquire semaphore, one render-finished semaphore per acquired
image, and a fence before command-buffer reuse. Streamline creation/enumeration/surface
and swapchain entry points are interposed. Proxy images are left in
`TRANSFER_SRC_OPTIMAL`; native images use `PRESENT_SRC_KHR`.

`--stress` skips pixel readback, retaining application fence synchronization. This
does not add artificial delays or idle waits to mask the pacer problem. The slower
pixel-readback tests can pass while this case fails; that is not a safe workaround.
Optional `-Modes native,loaded,unloaded,loaded-mailbox` runs the pixel-audit cases.
The executable defaults to FIFO; `--mailbox` selects MAILBOX. Exit 2 means a setup,
pixel-check, timeout inside the app, or Vulkan API failure. The runner records per-case
exit codes/timeouts in `results.json`; its own successful exit only means the runner
finished, not that validation passed. Logs include errors during teardown.

## Observed on 2026-11-05

RTX 5080; NVIDIA 617.14; Windows 10.0.26200; GPU Vulkan 1.4.351;
Khronos validation 1.4.367; Streamline 2.14.16.b742680bf.

| Test | Presents / resize / shutdown | Validation errors |
|---|---|---:|
| Standalone native MAILBOX stress | Completed | 0 |
| Standalone loaded pacer MAILBOX stress, generation Off | Completed | 3 |
| Standalone unloaded pacer MAILBOX stress | Completed | 0 |
| Application proxy probe, FIFO, native Reflex Off | Pixel checks and resize completed; exit 1 | 8 |

All failing messages are `VUID-vkQueueSubmit2-semaphore-03868` on
`nv.sl.dlss_g.cmdCtx.pacer.present-semaphore`, submitted by
`nv.sl.dlss_g.cmdQ.pacer`. Validation reports that the binary semaphore may still be
used by a presentation of an image that was not re-acquired before it is signaled
again for another image. The logs include duplicate SDK logging; the table counts
the application's validation callbacks, not occurrences of the VUID string.

Earlier slower standalone pixel audits completed 300 exact-pixel presents, resize,
and shutdown with zero errors in native, loaded FIFO, unloaded FIFO, and loaded
MAILBOX modes. An additional pixel audit with present IDs was also clean. These
controls explain why a low-rate window test alone is insufficient to approve the
runtime. FIFO also failed in the actual application probe, so it is not an accepted
workaround.

## Integration audit on 2026-11-09

The standalone and game both call `slInit` before Vulkan instance creation and route
instance and device creation through the interposer. This is the documented path
where the interposer adds plugin-requested extensions, features and queues and the
host does not need to call `slSetVulkanInfo`. The standalone log records the added
graphics, compute and native optical-flow queues. The host uses its own graphics
queue for rendering and presentation and the standalone checks that its family can
present to the surface. The official Vulkan sample uses the interposer as its loader.
[Manual Vulkan integration](https://github.com/NVIDIA-RTX/Streamline/blob/v2.14.16/docs/ProgrammingGuideManualHooking.md)
· [NVIDIA sample](https://github.com/NVIDIA-RTX/Streamline_Sample)

Both call the mandatory interposed Win32 surface, swapchain, acquire, present and
device-idle APIs. The final submission waits on the acquire semaphore before using
the acquired image and signals a binary semaphore indexed by that image. The host
passes that semaphore to the present hook and fences reuse of its command buffers
and acquire slots. Proxy images stay in `TRANSFER_SRC_OPTIMAL` for the pacer copy.
The game serializes its presentation calls, sets generation Off before replacing an
active swapchain, and drains pending input snapshots before their borrowed SDK
timeline can be destroyed. The repro now destroys the hooked surface before
`slShutdown`, which destroys the plugin manager that owns the surface-to-window
mapping. The game also stops a resize on failed drain and clears the old swapchain
if replacement creation fails, since Vulkan has already retired it.
[DLSS-G Vulkan synchronization](https://github.com/NVIDIA-RTX/Streamline/blob/v2.14.16/docs/ProgrammingGuideDLSS_G.md#160-how-to-synchronize-the-host-app-and-streamline-when-using-vulkan)
· [Interposer source](https://github.com/NVIDIA-RTX/Streamline/blob/v2.14.16/source/core/sl.interposer/vulkan/wrapper.cpp)
· [Vulkan swapchain creation](https://docs.vulkan.org/refpages/latest/refpages/source/VkSwapchainCreateInfoKHR.html)

With the same RTX 5080, 617.14 driver and signed Streamline runtime, all five
standalone cases completed 300 presents, resize, drain and teardown in two
runs. The layer reported 0 errors in native MAILBOX and 0 with the pacer
unloaded. With the pacer loaded and generation Off it reported 2 to 6 in
MAILBOX, 10 in FIFO (the layer's duplicate-message limit), and 2 to 4 in
IMMEDIATE. To add the latter two checks to the default cases, include
`stress-fifo` and `stress-immediate` in `-Modes`.

A representative `VUID-vkQueueSubmit2-semaphore-03868` callback reports
`nv.sl.dlss_g.cmdQ.pacer` signaling
`nv.sl.dlss_g.cmdCtx.pacer.present-semaphore` for native image 1 after presenting
native image 0 with the same semaphore, before reacquiring image 0. The host
only controls the separate semaphores supplied to the proxy. Present IDs label
presents and do not prove completion. A device drain also does not provide a
per-present completion fence for unextended Vulkan WSI. The pacer needs to
recycle its internal semaphore only after reacquiring the corresponding native
image and waiting for acquire, or use a supported present-completion fence on
its own native present. The native controls cover the tested driver and layer.
[Issue #112](https://github.com/NVIDIA-RTX/Streamline/issues/112)
· [Khronos semaphore reuse guidance](https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html)

The rebuilt game probes also completed 300 pixel-checked presents and resize
with 0 errors in native FIFO and 0 with the pacer unloaded. The loaded FIFO
probe completed the same pixel checks and reported 9 callbacks for the pacer
VUID. An initial native run separately exposed NGX resources leaking at
`vkDestroyDevice` and a DLSS DLL fault. The game now releases its own DLSS
features and allocations before Streamline shutdown, then shuts down direct
NGX while the Vulkan device is still alive. The native probe was clean after
that fix. The capability and retirement self-tests passed. The 2x CLI request
was rejected by the existing gate before generation could start.
[NVIDIA NGX Vulkan shutdown API](https://github.com/NVIDIA/DLSS/blob/main/include/nvsdk_ngx_vk.h)

## Experimental present fences

Build with `-BuildPacerFences` and add `fenced-fifo`, `fenced-mailbox` and
`fenced-immediate` to `-Modes`. Set `TOTK_PACER_FRAMES=1200` for eight
swapchain lifetimes per run. The layer must precede Khronos validation in the
instance layer list so validation sees the injected fence and host wait.

The layer recognizes Streamline 2.14.16's known pacer semaphore by the exact
Vulkan debug object name. It leaves the present wait list and both forms of
queue submission intact. For each affected native present it chains a new
`VkSwapchainPresentFenceInfoKHR`. Before forwarding a subsequent signal of
the same semaphore it waits on the fence, which guarantees the previous
present wait has released the semaphore. It drains remaining fences before
destroying the semaphore, swapchain or device. The shutdown counters distinguish
presents, reuse waits and teardown waits. Unknown names pass through untouched.
The prototype accepts the pacer's single-swapchain present shape without an
existing present fence.

On RTX 5080 driver 617.14, native and unloaded controls had zero errors.
With the pacer loaded and generation Off, unfenced FIFO, MAILBOX and IMMEDIATE
reported 10, 10 and 5 errors in 300 presents. With the layer, two runs of
1,200 presents per mode completed with zero errors. Each fenced run recorded
1,200 native presents, 1,192 reuse waits and eight teardown waits. The game
proxy probe also completed 310 exact-pixel presents across resize and shutdown
with zero validation errors.

For the development game, stage the layer DLL and manifest beside the
executable, set `VK_ADD_LAYER_PATH` to that directory and the Khronos layer
directory, then set `VK_LAYER_VALIDATE_SYNC=1`, `TOTK_VK_VALIDATION=1` and
`TOTK_EXPERIMENTAL_DLSSG_FENCES=1`. Stage the matching Super Resolution
`nvngx_dlss.dll` in the Streamline plugin directory if the shared NGX session
cannot see it next to the game. Use DLSS Quality and `--dlssg=2` for the
gameplay path that provides verified HUD-less inputs. To play or measure speed,
leave both validation variables unset and keep the rest: the layer works without
validation. If validation is requested but missing, the game refuses to start
with the layer. The multi-frame follow-up below describes how snapshots without a new input milestone are retired.

The 3440x1440 DLSS Quality gameplay test in MAILBOX reported 240 Streamline
presents after 120 active 2x application presents. The IMMEDIATE retest also
reached 240 after 120 and logged 1,428 intercepted native presents across the
whole run, including menus and loading. Both runs finished with zero Vulkan
validation errors. Fixed 3x through 6x requests in MAILBOX completed cleanly
but consistently reported about two presents per active application frame.
Auto selected 6x and reported roughly three presents per active application
frame while switching repeatedly between generation and Off. The requested
multiplier alone is insufficient to verify sustained output.

## Official runtime status

The official latest release remains 2.14.16. Issue #112 remains open, acknowledged
by NVIDIA; no documented supported fix for this semaphore failure was found in
the issue, current release/changelog, or NVIDIA Vulkan driver notes. Relevant sources:

- https://github.com/NVIDIA-RTX/Streamline/releases/latest
- https://github.com/NVIDIA-RTX/Streamline/blob/main/changelog.txt
- https://developer.nvidia.com/vulkan-driver
- https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html

Production activation remains Off by default. The experimental layer is a
separate opt-in route and requires debug utils and maintenance1 support.

## Multi-frame follow-up

Interpolating in foreground gameplay exposed three more faults, all in commands
recorded by `nv.ngx.dlssg.Evaluate` and Streamline. They are separate from the
present semaphore reuse. [Streamline issue #84](https://github.com/NVIDIA-RTX/Streamline/issues/84)
reports related ones. The layer corrects them for objects with NVIDIA's names:

- Each `nv.sl.dlss_g.clone.dlfg-output_*` image is created `UNDEFINED`, but its
  first barrier names `TRANSFER_SRC_OPTIMAL` as the old layout. Streamline's public
  `source/platforms/sl.chi/vulkan.cpp` ignores the requested initial state when it
  creates a texture. The layer changes the old layout of that first barrier to
  `UNDEFINED`. A command trace showed an output-sized kernel launch while each clone
  was writable and before it was copied to a swapchain image.
- Barriers around scratch, proxy and clone images cover shader access only,
  although the same images are cleared and copied. The layer adds transfer scope.
- A scratch buffer is filled again without ordering the fill after its earlier use.
  The layer adds a buffer barrier before the fill.

The retirement queue keeps a snapshot without an SDK milestone until a later
present supplies one on the same timeline, which Streamline signals in present
order. It drains the device only if the queue is full, or before a mode change,
resize or shutdown, and the oldest snapshot still has no milestone. An earlier
version drained whenever a full queue held any such snapshot. Streamline suspended
interpolation for the frame after each drain, which left another snapshot without
a milestone and repeated the drain about every 17 frames.

Tested on 2026-12-14 in focused gameplay with DLSS Quality at 2560x1440 requested,
IMMEDIATE and synchronization validation. Each run covers about 17 seconds:

| Request | Active application presents | SDK presents | Validation errors |
|---|---:|---:|---:|
| 2x | 135 | 269 | 0 |
| 3x | 135 | 403 | 0 |
| 4x | 135 | 537 | 0 |
| 5x | 135 | 671 | 0 |
| 6x | 135 | 805 | 0 |
| Auto, selecting 2x | 135 | 269 | 0 |

Each total is one present for the first active frame and the full ratio for every
later one. Interpolation stayed enabled until shutdown. Earlier SDK totals in this
file counted each present twice, because the state was also read before the present.

In separate 2x and 6x runs, a diagnostic build of the layer saved the images that
Streamline copied to the swapchain during a camera pan. Both runs moved about 15
pixels per application frame, divided into two or six even steps without repeated
images.

Not covered: long sessions under validation, and latency. The native menu offers Off, Auto
and 2x in the opt-in build. Higher ratios remain explicit `--dlssg` requests. Auto
selects at most 2x, keeps the proxy across brief timing gaps and requires 12
consecutive eligible frames before resuming.

The local evidence bundle contains source, logs, and runtime hashes, with no game
content or NVIDIA binaries. Nothing has been submitted to NVIDIA automatically.

### Changes while interpolating

Streamline's Reflex code calls `vkLatencySleepNV` on the host's present thread while its pacer thread presents the same
swapchain. Validation reported this as a threading error in one run. The layer now holds one lock around each of the two
native calls. The wait for the sleep semaphore stays outside it.

With that lock, four runs of one scripted sequence in the game had no validation errors: 6x, 2x, Auto, Off and 6x, the
menu opened and closed, two window resizes, focus lost and regained, minimize and restore, five mode changes 0.3 s apart,
then the window closed. Interpolation started again after each step that stopped it.

Closing the window used to abort inside the validation layer, because `ExitProcess` runs the unload handlers of
Streamline's libraries. A game with a Streamline session now ends without them, after its saves and caches are written.

### Pauses

Interpolation pauses while the settings menu is open and for frames without verified inputs. Switching the mode to Off
released NVIDIA's resources, and making them again froze the game for about 150 ms at each resume. The options now set
`eRetainResourcesWhenOff`. Choosing Off in the menu still unloads the feature, after `slFreeResources`. In a run at
3440x1440 without validation, five menu pauses made no new feature and no resume took 70 ms. Turning generation back on
after Off took 171 ms once. The scripted sequence above passed again with no validation errors.

The log gives the reason for each pause (`DLSS-G pause`), up to 200 a run. Some pauses in normal play remain: frames
where no scene was captured, and draws over the scene by fragment shaders that are not on the list in
`runtime/vk_dlaa.c`, `vk_dlaa_color_draw`.

### Speed without validation

Frames a second in one slow camera pan, 3440x1440, DLSS Quality, RTX 5080, as Streamline reports them. They were not
measured on the display.

| Frame limit | Request | Application | Presented |
|---|---|---:|---:|
| 60 | Off | 60 | 60 |
| 60 | 2x | 60 | 120 |
| 60 | 4x | 58.9 | 235 |
| 60 | 6x | 45.2 | 270 |
| 144 | Off | 96.5 | 96.5 |
| 144 | 2x | 76.7 | 153 |
