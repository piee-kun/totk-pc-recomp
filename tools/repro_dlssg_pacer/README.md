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

## Activation decision

The official latest release remains 2.14.16. Issue #112 remains open, acknowledged
by NVIDIA; no documented supported fix for this semaphore failure was found in
the issue, current release/changelog, or NVIDIA Vulkan driver notes. Relevant sources:

- https://github.com/NVIDIA-RTX/Streamline/releases/latest
- https://github.com/NVIDIA-RTX/Streamline/blob/main/changelog.txt
- https://developer.nvidia.com/vulkan-driver
- https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html

Production `pacer_validated` remains false. Actual 2x generation was not attempted
or verified. Existing Auto/fixed ratio settings and activation/retirement code are
preserved behind that gate. A supported NVIDIA runtime fix must first pass this
reproduction and the application proxy probe with synchronization validation; then
the existing 2x gameplay path must verify real SDK-generated presents, completion
milestones, retirement, resize, and shutdown before exposing active modes.

The local evidence bundle contains source, logs, and runtime hashes, with no game
content or NVIDIA binaries. Nothing has been submitted to NVIDIA automatically.
