## Sampled cube face ids are slice * 8 + face (2026-12-05, fixed)

RDNA2 image opcodes with a sampler address a cube face as `slice * 8 + face` (image address VGPRs);
opcodes without a sampler use `slice * 6 + face`. The translator stores cube faces as 2D-array layers
and passed the sampled face id straight through as the layer, so a cube array read the wrong cube and
face for every cube after the first, and clamped from cube 24 of 32 on. Sampled cube instructions now
load the layer as `face_id - 2 * floor(face_id / 8)`, the identity for a single cube, in the general,
LZ, depth-compare, explicit-LOD and bindless sample paths. The cube explicit-LOD SPIR-V test checks the
conversion. Effect: `PPSA21567 - ASTRO BOT` lit its scenes' ambient term from the wrong local probe cube;
the fix made Astro solid in the wall shadow and restored the reference's orange bounce light. Still
open: the implicit-LOD gather path loads a cube's coordinates without the [1, 2] window shift or this
conversion. Evidence: `docs/titles/robot-platformer.md`.

## GPU heap registration re-sorted every heap (2026-11-28, fixed locally)

`GpuMemory::SetAllocatedRange` rebuilt the whole heap index (a sort of every heap edge and a sweep)
for each new GPU mapping, so registering n heaps cost O(n² log n). `PPSA38500 - Grand Theft Auto VI`
maps many 64 KiB ranges while loading and spent about 20 s on one host thread there (two of three samples inside the rebuild),
long enough for its own watchdog to kill it when a 4K output was reported. A heap that overlaps no
existing span now inserts its own span, which is exactly what the full sweep would produce; a heap
that overlaps any span still rebuilds. Freeing a heap still rebuilds, because heap ids shift.
Existing GPU memory tests (adjacent, overlapping and gapped ranges) pass. Evidence:
`docs/titles/open-world-crime.md`.

## Rect lists outside the procedural three-vertex form (2026-11-28, built)

Primitive types 7 and 17 drawn with vertex buffers, as indexed draws or with more than three vertices
became a triangle strip, so a three-vertex rect showed as one triangle and longer lists as strips across
rects. `PPSA38500 - Grand Theft Auto VI` composites its frame through such a rect. These draws are now a
triangle list through a host geometry stage (`ShaderRectGeometry.cpp`). It emits the screen-space
bounding box of each rect's three shaded vertices, extends smooth outputs over the triangle's plane and
keeps flat parameters at the first vertex. The procedural form (three vertices, no vertex buffer,
vertex id 3) is unchanged. Rects whose vertex stage exports a layer or clip distance, whose pixel shader
needs interpolation geometry or fragment transport, or on a host without geometry shaders keep the old
single-triangle draw and log a warning. Evidence, limits and verification:
`docs/titles/open-world-crime.md`.

## Soft checks that go on to use a null guest pointer (2026-11-14, one site fixed, pattern open)

`VideoOutGetResolutionStatus` logged a warning when `status` was null or the handle had no session, then
wrote through both anyway, so a guest passing null faulted in the host instead of getting an error code.
Fixed: it now returns `VIDEO_OUT_ERROR_INVALID_ADDRESS` and `VIDEO_OUT_ERROR_INVALID_HANDLE`, as its
neighbouring calls do; valid calls are unchanged (VideoOut unit suites, 43 tests). The warn-and-continue form recurs across the
emulator (several hundred sites, most in the shader translator and register parsers); only sites that
dereference what they just found invalid are defects. Not observed in a title. Suggested direction: at
each such site return the documented error (`VIDEO_OUT_ERROR_INVALID_ADDRESS` or
`VIDEO_OUT_ERROR_INVALID_HANDLE` here, as neighbouring calls do) once the code is confirmed by a trace or
the published contract.

## Draw plan, binding layer: reuse per shader pair when every descriptor word repeats (2026-11-12, measured, not a lever)

Question: can a draw reuse the bound descriptor set and push constants of the previous draw with the same
stage and shader when its storage, texture and sampler descriptor words are identical? A temporary diagnostic
(not committed) compared the words of every graphics bind with the previous bind of the same (stage, shader),
timed the storage, texture, sampler and finalize stages, and compared the bound set and push constants. A
repeat counts as safe when it also falls in the same submission with no host write to guest memory between.
Rule fixed before the runs: build a guarded reuse only if safe repeats hold at least 3 ms per frame in the
sandbox world or 3 us per draw in the robot platformer, with the compare under half of it and the outcome
equal in at least 99 % of them.

| | `PPSA17221 - Minecraft`, world | `PPSA21567 - ASTRO BOT`, dunes |
| --- | --- | --- |
| Draws per frame, binds per draw | 5,040, 1.69 | 490-650, 1.5 |
| Binding stages | 6.2 ms per frame | 7.9-9.9 ms per frame, 13.7-20.2 us per draw |
| Every word repeats | 10.6 % | 15.5-16.5 % |
| Repeats except storage bases | 39.5 % | 54-56 %, holding 5.4-7.0 us per draw |
| Safe repeats, time they hold | 10.5 %, 0.67 ms per frame | 13-14 %, 0.8-1.3 us per draw |
| Outcome equal on safe repeats | 98.4 % | 30-39 % |
| Compare as written (unoptimized) | 0.65 ms per frame | 0.5-0.6 us per draw |

The rule fails in both titles: safe repeats are few and are the cheap binds. In the robot platformer the
outcome differs on most safe repeats, so the words alone are not a valid key there; what else changes was not
traced. The test is all-or-nothing per shader pair. It does not price a persistent slot per texture
descriptor, which is what the robot platformer's binding cost (8-10 ms per frame at about 600 draws) would
need; that is workstream D of `performance-architecture-plan.md`. One run per title.

## End-of-pipe clock marks of one submission share one value (2026-11-12, defect, fixed 2026-11-14)

`GraphicsRenderWriteAtEndOfPipeClockCounter` records a label whose callback writes the clock when the
label fires, which is when the host submission that holds it completes (`GraphicsRenderEop.cpp:272-296`).
Every clock mark of one host submission therefore gets nearly the same value, whatever work lies between
the marks. Observed in `PPSA21567 - ASTRO BOT` with a temporary diagnostic (not committed): about 8,700
clock values a second, about 440 a frame, written in pairs 0x20 bytes apart; the two values of a pair
differ by about 0.02 ms, so a guest that subtracts them reads close to zero GPU time for the work between
them.

- **Effect, one run, not established.** With every mark written at least 0.1 ms after the previous one
  (a diagnostic, not a model of the GPU) the title drew 6 draws at 2432x1368 against 2,117 without the
  spacing and nothing below 1920x1080. That run reached gameplay later than the other, so the frame-rate
  effect of correct marks is open (`docs/titles/robot-platformer.md`).
- **Fixed (2026-11-14).** Each clock mark now records a bottom-of-pipe device timestamp at its place in
  the stream, in order with deferred draws; when its label fires the timestamp is read and converted to the
  guest counter through a calibrated device/host clock pair (`VK_KHR_calibrated_timestamps`, or the EXT
  name, in the domain the host performance counter reads), retaken at most every 100 ms. Timestamps wrap
  at the queue family's valid bits, so the distance to the calibration is sign-extended from them; a mark
  never lies after the moment it is published. Devices without the extension or the host domain, and
  queues without timestamps, keep the completion time.
- **Verified, one run, Intel Arc A770, dunes route.** The device path engaged (logged at device creation);
  a temporary diagnostic (not committed) printed marks of one submission about 3.3 us apart in device
  time, published 18-54 ms after they were written, where before they shared one value. The close-up dune
  scene (capture checked) ran at 16.4-16.9 fps against 15.0-15.6 fps for the same scene in an earlier
  run that carried timing stamps; the cost of 440 timestamps a frame has no clean control yet.
- **No frame-rate lever in the dunes.** The title's main targets stay at 1920x1080 there with over-budget
  marks too (`docs/titles/robot-platformer.md`); its dynamic resolution has no level below that.

## Guest rewrites of what a batch read, one and two submits later, and the one-batch-ahead estimate (2026-11-12, measured)

Stage B0.2 of `performance-architecture-plan.md` (section 6 holds the table). Serial submit, Intel Arc
A770, a temporary diagnostic (not committed) that hashed every guest range the command processor and the
draw front read for a batch and rehashed it at the next submit's entry and return and at the entry of the
submit after it. A hand-made change was reported in every window.

- **Descriptor tables and shader code.** None changed by the next submit's return: `PPSA17221 - Minecraft`
  about 30 M entries over two runs, `PPSA21567 - ASTRO BOT` 1.57 M, `PPSA21402 - Balatro` 1.77 M. The
  sandbox title rewrites 72-79 % of them before the submit after that.
- **Copies.** Vertex and index copies change before the next submit (the sandbox title about 5,600 vertex
  and 5-14 index entries per run, the card title 8 vertex entries). Storage changes include GPU writes and
  are not attributed.
- **Consequence.** A submit that returns before decode and holds one batch in flight has to capture the
  vertex and index copies; descriptor tables need a capture only beyond one batch. Lower bound: equal
  bytes at two instants do not prove that nothing was written between them.
- **Card title, 2026-10-23.** Its boot failure under an unbounded early return is not explained by reuse
  within two submits: none of the descriptors it read had changed two submits later.
- **What one batch ahead would gain** (one more run each, per-batch timeline of the serial submit,
  replayed with a submitter that returns once the previous batch is decoded; release drains not
  modelled). `PPSA17221 - Minecraft`, world: 20.3 batches a second, decode 70 % of the span and the
  guest's gap 29 %, estimated x1.43. `PPSA21567 - ASTRO BOT`, dunes: 97 batches a second (about five
  a frame), decode 92 % of the span including its waits on the GPU, guest gap median 0.04 ms, at
  most x1.08. With each release drain on the submitting thread waiting for the batch in flight (a
  third run: 979 drains in 671 of 827 gaps, starting at a median 0.82 of the gap), the sandbox
  title was estimated to keep x1.29 of its x1.42. A probe that made the submit wait for the previous
  batch's decode (temporary, not committed) disproved that: at the same scene the frame rate did not
  move (19-23 against 18-22 fps), because the release drains on the submitting thread then waited for
  the batch in flight and its host GPU tail, 22.4 ms of each guest gap against 0.9 ms, while the
  decode grew from 33-34 to 37-42 ms. With the release drain also skipped for ranges that touch
  nothing (temporary, unsafe against late host writes), the sandbox title gained about x1.21 at the
  same scene, but the robot platformer then stops at boot (frame 1, no present), with the signature
  of the 2026-10-26 stop: a batch suspended on a CPU-written label must not return its own
  submitter. No graphics batch in either title has its waits already satisfied at submit entry,
  but every wait of the sandbox title and 91.8 % of the robot platformer's are written by an earlier
  packet of the same submission. A temporary rule that returns early only the batches whose every
  memory wait is written by an earlier packet of the same batch passed three boots: the robot
  platformer (80 % of batches early, every host-produced release kept serial), `PPSA21402 - Balatro`
  (every batch early) and the sandbox title (every batch early, about x1.20 with the drain skip).
  Before building it: the writer of the vertex and index bytes that change one batch ahead, and the
  in-flight batch's overlap with the releases the drain skip lets through
  (`docs/bringup/performance-architecture-plan.md`, section 6).

## Performance plan, stage 0: release census and draw-front coverage (2026-11-12, measured)

Measurements that the performance architecture plan asked for before any build
(`performance-architecture-plan.md`, section 6, holds the tables). Intel Arc A770, serial submit, a
temporary diagnostic (not committed).

- **Memory release.** `PPSA17221 - Minecraft`, world, two runs: 40-53 quiesce transactions a second for
  98-188 released ranges; 1.4-2.6 % of the ranges overlap a memory object and 4.6-7.8 % a device-address
  range; the action takes 0.06-0.08 ms and the drain before it 0.35-0.42 ms on average, 16-21 ms at worst.
  91 % of the released addresses had been released among the previous 256. The count excludes the
  `ObjectsOnly` sweep that the command processor runs once per batch, which is not a guest release.
  `PPSA21567 - ASTRO BOT` released nothing in its window.
- **Draw-front coverage.** In batches of at least 64 draws the last item without prepared inputs sits at
  0.998 of the batch's time in the sandbox title (always a draw the front had not reached yet) and at 0.988
  in the robot platformer (an auto draw or a dispatch, which the front never prepares). The draw front as
  it stands cannot stand for the guest reads of a batch.
- **Drain split and replay time** (one more run each). The sandbox title's drain is mostly ring waits
  (0.96 ms per frame, including the tail of a batch after its decode signal; ring not identified) and
  only 0.20 ms per frame of the command processors' `SubmitAndWait`, so the release work (A) removes at
  most about 1.2 ms per frame under the serial submit. The draw front's replay costs 2.88 us per prepared
  record in the sandbox title (14.3 ms per frame against 35.3 ms of command
  processor) and 20.2 us in the robot platformer (9.6 ms per frame, GPU 89 % busy). An early-returning
  submit is estimated at most about 28 fps in the sandbox title, bounded by the command processor; not measured.
- **Still open.** Whether a queued batch reads a released range and whether a mapping reuses released
  addresses before the queued batches end; both need a submit that returns early.

## Draw plan, render-target layer: repeat rate and ceiling (2026-11-12, measured, not built)

Question: can a draw plan skip the render-target work of a draw whose targets repeat the previous draw's? A
temporary diagnostic (not committed) timed, per non-indirect indexed draw outside a geometry pass, the target
description (`DescribeRenderDepthInfo`, `DescribeRenderColorInfo`) plus everything from the resolution cohorts
through materialization to `CreateFramebuffer`, and called a draw a repeat when its framebuffer and depth image
equal the previous draw's.

| Title, scene | Draws | Repeat | Cost on a new target | Cost on a repeat |
| --- | --- | --- | --- | --- |
| `PPSA17221 - Minecraft`, world | 2.9 million | 98.5 % | 1.86 us | 0.71 us (description 0.16) |
| `PPSA21567 - Astro Bot`, intro to dunes | 0.7 million | 96.9 % | 8.37 us | 1.67 us (description 0.34) |

The ceiling before any guard is about 0.71 us x 5.4k = 3.8 ms per frame in the sandbox world and about
0.6 ms per frame in the GPU-bound robot platformer (370 draws per frame). A sound guard must still re-check the
target registers and the validity of the materialized objects, whose writes the global epoch cannot bound
(see the `GpuMemoryResetHash` memo exclusion below); its cost was not measured. Not built for now: the
sandbox world stays under the stage rule (at least 1 us per repeated draw), and the robot platformer passes it
but is GPU-bound at 370 draws per frame. Reopen it for a command-processor-bound title with the robot
platformer's target cost, or once a guard is measured. The binding layer is the next one to measure: its
repeat rate under the by-address rows of 2026-11-11, which made buffer bases per-draw data, is unknown (the
2026-10-27 figures in `cp-draw-plan.md` predate them).

## Shader ids of prepared draws built on the draw front (2026-11-12, built)

The vertex and pixel shader ids serialize every field of the input infos and were built on the command
processor for every draw, about 7.6 % of its thread in the `PPSA17221 - Minecraft` world profile. The draw
front, which already prepares the input infos of indexed draws ahead and runs about four draws for each one
the processor records, now also builds both ids. The processor moves them into the pipeline lookup.

After it takes prepared inputs the processor still sets two pixel fields the pixel id reads: the host-to-guest
scale (resolution cohorts) and the dual-source blend flag. The front keeps their prepared values, and the
processor reuses the ids only while both are unchanged; otherwise it builds them as before. Probe and tap
fields are the only other fields it sets, and a draw takes no prepared inputs while a probe selector is set.
A geometry pass also takes none. The id layout is unchanged, so module caches stay valid.

- Correctness check (temporary diagnostic, not committed): every draw that reused prepared ids also rebuilt
  both ids on the processor and compared them. A forged id with one extra word was reported as different.
  `PPSA17221 - Minecraft` world: 950,000 draws, 0 differences. `PPSA21567 - Astro Bot`, intro to dunes:
  650,000 draws, 0 differences, and 700,000 with 0 differences at a fixed 960x540 render-target resolution
  (scaling applied, 1/4). No draw in the three runs fell back because of the two pixel fields, so the fallback
  has not run live.
- `PPSA17221 - Minecraft` world, previous code and new code alternating in 4 s windows of one run (the old arm
  builds no ids on the front and rebuilds both on the processor; 20 new and 22 old 1 s samples at 5.2-5.7k
  draws per frame): command processor 36.3 against 38.2 ms per frame, 6.22 against 6.46 us per draw, median
  frame time 51.0 against 52.5 ms, mean 19.83 against 19.18 fps (+3.4 %). Prepared inputs were taken by
  91.1 % and 91.9 % of draws, so the slower front costs no take rate. A first run whose old arm still built the
  ids on the front gave 34.1 against 35.4 ms per frame.
- `PPSA21567 - Astro Bot`, the first alternation from 100 s (the run stayed in the intro cinematic, whose image
  looked correct but was not compared with a matched scene): command processor 244 against 246 us per draw and
  every timed draw stage equal, pipeline setup 2.08 against 2.07 us. About 370 draws per frame, so the ids
  cost little there. No frame-rate claim.
- Not run: `kyty_agent playable-regression`, a title whose pixel programs read a scaled fragment position, a
  second GPU.

## Per-draw input infos no longer zeroed through a default std::optional (2026-11-12, built)

GCC 16 (libstdc++ 16, -O3) zeroes the whole storage of a default-constructed `std::optional<T>` local. The
analysed vertex and pixel input infos and the geometry front of an indexed draw were such locals, so every draw
zeroed about 29 KB, also the 86 % of draws that take prepared inputs and never touch them. They now live in a
`std::unique_ptr` built only when the draw needs them (the analysed infos are value-initialized, as before).

- `PPSA17221 - Minecraft`, world (5.2-5.7k draws per frame): old and new cost alternating every 1,024 draws in
  the same run (the old arm re-created two of the three zeroed locals, 18.3 of 28.8 KB), about 2.1M draws per
  arm: 5.43 against 5.24 us per draw (5.54 against 5.38 over the last third). Scaled to the full 28.8 KB, about
  0.25-0.29 us per draw, 1.2-1.4 ms per frame. The heap allocation on draws without prepared inputs is not
  priced separately.
- Frame rate, together with the AVX2 index scan below, `PPSA17221 - Minecraft` world: both old paths
  (scalar scan and the three zeroed locals) restored in alternating 4 s windows of one run, 1 s samples at
  5.2-5.7k draws per frame, 14 new and 16 old. Command processor 36.1 against 37.9 ms per frame, 6.17 against
  6.52 us per draw, median frame time 49.5 against 51.5 ms, mean 19.57 against 19.09 fps (+2.5 %); the median
  of the 1 s rates moves only from 19.75 to 19.79, since each sample counts whole flips. A first run reached
  only 16 s of world before the player died (5 and 6 samples) and is not counted. A repeat run (same route,
  21 new and 22 old samples) gave a command processor of 34.4 against 36.8 ms per frame, 5.95 against
  6.34 us per draw, median frame time 48.0 against 50.0 ms and mean 20.73 against 19.49 fps (+6.4 %).
- `PPSA21567 - Astro Bot`, walking dunes, same image at 108/125/145 s and the same pre-existing
  `gfx_storage_frontier` event: 20.8 fps median, 40.7 us per draw (earlier runs 18.8-19.8 fps, 45.8-46.4 us).
  A first run on a loaded host gave 16.8 fps and 71 us per draw and is not evidence.

Excluded while looking for per-draw processor time in the same scene (no code kept):

- **Shader ids computed ahead of the command processor.** The pixel and vertex ids read fields written on the
  command-processor thread after the prepared inputs are taken (dual-source blend, resolution cohort and
  host-to-guest scale, device-address binding, clip probe), so they cannot be built ahead. Superseded the same
  day by the record above: the processor sets only the host-to-guest scale and the dual-source flag of those,
  both guarded; the device-address fields are set by the input analysis itself, and probes never take prepared
  inputs.
- **A memo of `GpuMemoryResetHash` on a global write epoch.** About 2.5 hashes reset per draw, 198 ns each
  (about 2.5 ms per frame); 94-99 % repeat a recent key, but only about 0.2 % find the global epoch unchanged.
  A memo would have to be range-aware.
- **Lock contention in `GpuMemoryResetHash`.** A temporary `try_lock` saw no failure over the run, and each lock
  costs about 10-15 ns; a lock against `try_lock` microbenchmark showed no difference.

## Index min/max scan with AVX2 (2026-11-12, built)

An indexed draw whose indexes are read from the guest's own pages scans them for their smallest and largest
value, to bind only the vertex records it fetches (`GraphicsRenderIndexValueRange`). The base x86-64 target has
no unsigned 16- and 32-bit vector min/max, so the compiler emulates them with several instructions per vector.
The same loop is now also compiled for AVX2 and chosen on first use when the host has it (x86-64 with GCC or
Clang; other builds keep the base loop). The result is the same.

- `PPSA21567 - Astro Bot`, walking dunes (captures at 108, 125 and 145 s), profile from 110 to 130 s: the scan
  held 469 of the 2,151 samples in the packet loop of the command-processor thread (self time), all from that
  indexed-draw path; the thread was on the CPU about 59 % of the window. Base and AVX2 alternating every 1,024
  calls in the same run, about 147k calls each: 12.9 and 14.3 GB/s (16- and 32-bit indexes) against 35.5 and
  58.9 GB/s, 12.7 against 3.2 us per call. Same-run 4 s windows in the walking dunes (one run, 15 one-second
  samples from 5-6 windows per arm): the draw state-setup row, which holds the scan, fell from 22.8 to 13.9 us
  per draw and from 13.3 to 8.2 ms per frame. Frame rate: median 19.82 against 19.78 fps, mean 19.45 against
  18.67; the GPU was busy 95-96 % in both, and the freed processor time went to fence and `WAIT_REG_MEM` waits
  (+1.9 and +3.0 ms per frame). No frame-rate change is claimed there: the dunes need GPU work. In the dunes
  intro (another run): median 17.8 against 16.8 fps.
- `PPSA17221 - Minecraft`, world (alive, 5.2-5.7k draws per frame, about 20 fps): 0.31 against 0.15 us per call
  over about 1.7M calls per arm (about 3.5 KB of indexes per draw), about 0.85 ms per frame.
- A temporary counter saw 98 % (Astro) and 83 % (Minecraft) of the scanned bytes repeat the same address, count
  and width within the last 8,192 scans. A memo of the range would need the guest's writes to those pages
  tracked, which this path does not do today; not built.

Unit test: `EmulatorIndexValueRange` (lengths 2 to 70, unaligned start, values on both sides of the top bit); it
runs the variant this host's CPU selects. Not run: other titles, `playable-regression`, the second GPU, a host
without AVX2. Two of the four windowed Astro runs left the route (space and the hub); one reached the intro only.

## Pending compute-fill scan stops once every pending fill was seen (2026-11-12, built)

Every draw discards, for each of its color and depth targets, the pending compute color fills it overlaps
(`ComputeColorFillEvents::DiscardOverlaps`), and the scan visited all 64 slots of the table. It now stops once
it has seen every pending fill; what it discards is unchanged. Measured against the full scan in the same run
(arms alternating every 16,384 draws), emission row, new minus old:

- `PPSA21567 - Astro Bot`, walking dunes (captures at 108, 125 and 145 s): median -0.11 us per draw (mean
  -0.29, pulled by a few windows that swing about 1 us on their own), 10 of 13 windows lower, 213k draws per
  arm. A second run that did not reach the walking dunes (one black capture, not examined): median -0.20, mean
  -0.33. Over both runs 38 of 54 windows are lower. A temporary counter saw roughly 3.7 scans per indexed draw
  (counters read at different moments), with the table empty in 62 % of them. At about 615 draws per frame that
  is roughly 0.07 to 0.18 ms per frame.
- `PPSA17221 - Minecraft`, world: -0.03 to -0.06 us per draw, within noise (131k to 590k draws per arm).

The gain sits at the 0.1 us threshold this work uses; the change is kept because it does less work for the
same result. The total per-draw time moves by several us between windows in both titles, so no frame-rate
change is claimed. The committed build was not run on a title; the measured arm ran the same scan.
Not run: other titles, `playable-regression`, the second GPU.

## Indexed-draw shader inputs prepared ahead of the command processor (2026-11-12, built)

A second thread prepares the shader inputs of direct indexed draws ahead of the command processor in every
title. Records, cross-checks and measurements: `docs/titles/sandbox.md`, "Shader inputs of indexed draws prepared
ahead of the command processor". Checked on `PPSA17221 - Minecraft` and `PPSA21567 - Astro Bot` only; titles
that depend on label write-backs, `playable-regression` and the second GPU were not run.

## Device wait-idle races a queue submit under the validation layer (2026-11-11, fixed)

One 63 s run of `PPSA21402 - Balatro` with the validation layer loaded stopped with exit 65 on a threading
report: `vkDeviceWaitIdle` on one thread while another was in `vkQueueSubmit` on the same queue. The new storage
read path was not engaged in that run (no buffer read by address); the next run of the same binary ended with
exit 0 and no report. Vulkan requires external synchronization of every queue for `vkDeviceWaitIdle`. The
three callers, `VulkanRecreateSwapchain` (`Window.cpp`), `DebugOverlayShutdown` and
`DebugOverlayOnSwapchainRecreated` (`DebugOverlay.cpp`), hold at most the window mutex, which the command
processors do not take to submit. The report has no stack, so which caller ran is not known.

- **Fix.** The three callers wait for each queue with `vkQueueWaitIdle` under that queue's submit mutex
  (`VulkanWaitQueuesIdle`, `GraphicContext.h`), the lock every submitter already takes. No device-wide wait is
  left in the emulator.
- **Verification.** Before the fix, 2 of 3 validation runs of `PPSA21402 - Balatro` stopped with exit 65; after
  it, a validation run with the layer loaded ended with exit 0 and no report. One run after the fix is not proof
  for an intermittent race; the change removes the unsynchronized call it reported.

## Vertex streams from guest pages: engagement by title and GPU (2026-11-11, built)

A vertex stream inside one imported run of direct memory, with no live GPU
object on its pages that may hold an unpublished result, is bound from the
import buffer (design and world measurement: `docs/titles/sandbox.md`,
first record). Counts below come from a temporary census in always-on runs,
strict, 60 fps limit; "cross-check" compares the page count with a walk of
the overlapping objects for one in 16 streams bound in place, and "forced"
replaces the count's answer with "none" for one in 16 refusals.

| Title | GPU | Bound in place | Refused by the page count | Tail fetch | Cross-check | Forced |
| --- | --- | --- | --- | --- | --- | --- |
| `PPSA17221 - Minecraft` (world) | Intel A770, ANV | 98.8 % | 1.2 % | 427 streams | 180,311, 0 missed | 16,344 of 16,344 |
| `PPSA21402 - Balatro` | Intel A770, ANV | 67.2 % | 32.8 % | 0 | 36,240, 0 missed | 17,697 of 17,697 |
| `PPSA21402 - Balatro` | AMD integrated, RADV | 67.3 % | 32.7 % | 0 | 37,126, 0 missed | 18,062 of 18,062 |
| `PPSA09076 - DREDGE` | Intel A770, ANV | 97.8 % | 0.7 % | 1.5 % | 23,729, 0 missed | 167 of 167 |

- Every refusal was writable storage in use on the stream's pages.
- Index buffers are bound the same way (same day, temporary counter): 99.9 %
  of the indexed draws of the `PPSA17221 - Minecraft` world were eligible,
  2,757,586 of 2,768,896 were bound in place in `PPSA09076 - DREDGE`, and
  425,983 of 425,984 in `PPSA21402 - Balatro` on the AMD integrated GPU. The
  import capability asks for vertex and index usage together and passed on
  both drivers.
- Both `PPSA21402 - Balatro` runs held 60 fps for 90 s with exit 0 and show
  the same table, cards and text.
- The premise that no bound range changes before its submission completes
  was measured under the serial submit only (`docs/titles/sandbox.md`).
- Not measured: GPU time on the AMD driver, and any title that rewrites a
  bound vertex range before its draw executes (none is known).

## Replacing a registered range leaves its chunks' buffers alive (2026-11-11, open, found by reading)

`GuestDeviceAddressRegisterRange` (`GuestDeviceAddress.cpp:1452`), when
called for a base address that is already registered, removes the old
range's chunks from the table and overwrites the range without destroying
their import buffers and memory, unlike the release and invalidation paths
(`DestroyChunk`). No run showed a failure from it; it would leak the
imports of a re-registered range. Direction: release the replaced range's
chunks through the quiesced invalidation before overwriting it.

## Buffer copies with awkward sizes cost host time in the Intel driver, intermittently (2026-11-11, open)

Mesa 26.2.6 (Intel, Xe) records `vkCmdCopyBuffer` through the same surface
helper as the buffer fill (`isl_surf_from_mem`, also used by fast clears).
The element size comes from the lowest set bit of source offset, destination
offset and size, so a copy can have 1-byte elements. Above 16384 elements
the driver tries heights one division at a time; an element count with a
large prime factor walks the whole count. Up to 16384 elements is free.

- **Measured.** `PPSA17221 - Minecraft` while the player walks, leaf
  profiles of the graphics command-processor thread, driver frames named from
  its debug information. The loop took 8.1%, 3.1% and 2.9% of the thread in
  three runs (about 7.5, 2.6 and 2.5 ms per frame) and none in four others.
  Where present its samples come in steps of about 17 ms per second: single
  calls of about 17 ms and equal cost, 0-6 per second. The vertex-binding
  stage exceeds the run without the loop by about the loop's time per draw
  (1.27 against 1.48 us, 0.65 against 0.50 us); the other stages stay within
  0.1 us. The call sits inside the vertex-binding timer.
- **Timed per call site, one run.** Eight copy sites, the fill helper, three
  direct fills, six image clears and the render-pass begin. The loop did not
  appear in that run and no call took more than 0.81 ms. Copies over 16 KiB
  that are not a multiple of 16 KiB, per frame: pending storage results into
  vertices (`GraphicsRenderBind.cpp:2616`) 3.0, the device-address arena and
  staging copies (`GuestDeviceAddress.cpp:1961`, `:1965`) 3.3 each.
- **Not identified.** Which site makes the 17 ms calls, and whether guest
  address alignment is what varies between runs.
- **Direction.** Record copies through a helper beside `VulkanCmdFillBuffer`:
  a region over 16 KiB as a body in whole 16 KiB plus a tail below 16 KiB,
  regions up to 16 KiB or in whole 16 KiB left as they are. Each split adds
  one driver copy. The direct fills (`GraphicsRenderAttachments.cpp:510`,
  `:513`, `GraphicsRenderContext.cpp:392`) still pass their own sizes. A
  clean binary can show no loop at all, so verification needs a per-call
  witness, not samples. Every profiled run of this title reports the loop's
  ms per frame: it moved command-processing time by about 1 us per draw
  between two runs.

## Guest memory copies took a global lock to notify the tracker (2026-11-11, fixed)

Guest memory copies and fills in the C-string handlers notify the dirty-page
tracker before they write. The notifier copied its whole callback table
under one process-wide mutex to call one pointer. In `PPSA17221 - Minecraft`
while the player walks (one counted run) that was about 602,000
notifications per frame on the thread(s) the probe flagged, 41 bytes each,
and 182,000 on the other guest threads; 99.4% of the page lookups behind
them end at an empty slot.

- **Fix.** The notifier pointer is published apart from the table when the
  callbacks are installed and read with acquire ordering; installation and
  the other dispatchers keep the lock.
- **Measured.** One sampled world run afterwards: the submitting thread's
  user time is 12.3 ms per frame against 16.7-18.6 ms in four runs before;
  host mutex calls plus the notifier are 4.9% of its samples against 25%.
  About 4 ms of the drop is attributed to the change (mutex 2.9 to 0.5 ms,
  notifier 1.7 to 0.1 ms); the other 2 ms is not explained by it. No
  frame-rate claim (`docs/titles/sandbox.md`).
- **Verified.** The dirty-tracking unit suites, the callback contract test
  and the three repository gates pass. `PPSA34971 - Hollow Knight:
  Voidheart Edition` reaches its title menu and holds the 60 fps limit to
  75 s (its intro videos did not play in that run).
- **Closed, under the bar.** The dirty-page part of each notification costs
  about 5.2 ms per frame on that thread (leaf share), nearly all for
  untracked pages. Rounding with a mask instead of the two divides was built
  and measured in one world run: 5.19 to 4.29 ms per frame, against the
  2.35 ms it had to deliver, so it was not kept. `NotifyWrite` fell from
  11.9% to 0.3% of the thread's samples while `FindWritePage` and `Instance`
  rose from 9.7% to 21.1%: the cost is the table probe for an untracked
  page, which an early exit for an untracked page still pays.

## A write-back on a shared page reads as a guest change (2026-11-10, fixed)

Before a draw reads a storage result that has not reached guest memory, the
command processor may serve it from the device only if the guest has not
written the range since the device wrote it
(`GpuMemory::StorageIsWholeGuestContent`). The dirty-page tracker answers per
page, so when another object's write-back copy notified a page that both
ranges share, the range read as changed and the draw waited on the host. In
`PPSA17221 - Minecraft` one 30,720-byte range waited 4.36 ms per frame this
way while a kept hash showed its bytes unchanged. A notification also gives
the page its write access back, so the tracker cannot be refined by byte
extents; only the bytes can decide. The write-back re-baseline now keeps
hashes of the range's partly covered first and last pages, and when the
tracker reports a change, the range is taken as whole guest content if every
fully covered page is clean and both slices still match under a stable read
(`GpuMemory::ConfirmStorageEdgesUnchanged`). In one world run the check passed
490 times in about 389 frames, deliberately corrupted pairs never passed (32
waits), and fence waits read 2.09 ms per frame (5.80 in the run that tagged
the cause); in `PPSA21567 - ASTRO BOT` it rarely ran, last error and
allocations matched the control, and the intro cinematic showed no defect.
Fixed in `443032ed0`; snapshot publication keeps the page-granular gate
(open). Evidence in `docs/titles/sandbox.md`.

## Superseded overlay snapshots held the snapshot staging (2026-11-10, fixed)

An overlay that serves device-address readers also copies the result to a
16 MiB host-visible staging, which write-back completion publishes. Its slot
was freed only when an end-of-pipe write-back took the snapshot
(`GpuMemory::PublishStorageSnapshotsLocked`). A snapshot that its object's own
write-back superseded is never published, yet it kept its slot until such an
event; in `PPSA17221 - Minecraft`, which raises none, the staging filled about
10 s after boot and every later overlay was refused, so the draw waited on
the host. Submission completion (`GpuMemory::CompleteSubmission`) now frees
superseded snapshots whose copy has finished; publication already skipped
them, so guest memory receives the same bytes. In that title no staging
allocation was refused in the world and fence waits read 11.8 against 13.0
ms per frame in one pair of runs (1.8, 11.8 and 5.8 ms in later runs on the
fix, see the shared-page record above); in `PPSA21567 - ASTRO BOT` the take path
still ran and 3,183 superseded snapshots were freed at completion, with the
intro cinematic rendering as in the control. Fixed in `d2ff690bc`; evidence in
`docs/titles/sandbox.md`.

## Populated-page query walked the backing past its range (2026-11-10, fixed)

Importing a physical span asks which of its pages the shared memfd backing
holds (`sys_virtual_query_shared_backing_data_pages`,
`source/lib/Sys/src/SysLinuxVirtual.cpp`). The query found each populated
extent with `SEEK_DATA` and its end with `SEEK_HOLE`; the kernel answers
`SEEK_HOLE` by walking every populated page up to the next hole, and in a
densely populated backing that hole lay far past the span. In
`PPSA17221 - Minecraft` each import call queried 0.56 MiB and walked about
900 MiB past it: 3.6 ms per call, 94% of import time. The query now issues
one `SEEK_DATA` per page, which answers a populated page at once and skips a
hole in one call, so its cost follows the span's pages (about 0.4 us each on
the host). Same route and save: 44 us per call, residency 0.63 against 4.18
ms per frame. The cost is now linear in the span's pages (about 0.1 ms per
densely populated MiB, once per import); the largest spans other titles
import are not measured. Fixed in `67d6e9a95`; the unit test covers a span
inside a longer populated run. Evidence, the residency regimes and the
`PPSA21567 - ASTRO BOT` check are in `docs/titles/sandbox.md`.

## Which titles record geometry passes (2026-11-10)

Normal runs count no geometry passes, so the earlier cross-title runs could
not show which titles exercise the geometry path. A temporary counter (not
committed) counted, from the first indexed draw on: host-read geometry
passes (`RecordGeometryPass`), passes whose draw arguments are read on the
device (`RecordGeometryIndirectPass`, `fdd43102c`) and draws that
`ResolveGeometryDraw` refuses at the geometry output limit.

Intel Arc A770, Mesa 26.2.6 (ANV, xe), Linux 7.2.14. Executable
`d7e28199d` plus the counter, Release. One strict run per title, 60 fps cap,
`PrintfDirection = Silent`; `PPSA21567 - ASTRO BOT` on its still dune view
route to 116 s, the others 125 s on `scripts/input/reach_first_gameplay.pad`
with captures at 60 and 115 s. Every run exited 0.

| Title | Host-read passes | Device-read passes | Captures |
| --- | --- | --- | --- |
| `PPSA21567 - ASTRO BOT` | 111,128 by 110 s | 2,542 | the still dune view at 116 s, intact |
| `PPSA09809 - OCTOPATH TRAVELER II` | 8,257 by 100 s, from the start | 0 | the traveler selection map at 60 s and the intro narration card at 115 s, intact |
| `PPSA03969 - F.I.S.T.: Forged In Shadow Torch` | 12,192 by 105 s, from about 20 s | 0 | cutscenes at 60 and 115 s, intact |
| `PPSA28311 - Absolum` | 0 | 0 | not reviewed |
| `PPSA09076 - DREDGE` | 0 | 0 | not reviewed |
| `PPSA21402 - Balatro` | 0 | 0 | not reviewed |

- **Device-read geometry draws run only in ASTRO BOT among these six
  titles.** None of the other five reaches that path on these routes; the
  other installed titles were not counted. In the still dune view the
  counter gives about 26-30 host-read passes and about one device-read pass
  per frame at 14-17 fps; the counter's clock starts at the first indexed
  draw, so its 5 s windows line up with the frame samples only to within a
  few seconds. Over 107-116 s this run took no alias wait and carried the
  heavier guest work of the probed run without it in
  `docs/titles/robot-platformer.md` (44.4 submits and 5.6 MB of uploads per
  frame against 44.4 and 5.4 MB there; render engine 49 ms per frame;
  16.3 fps).
- **OCTOPATH TRAVELER II and F.I.S.T. run the host-read geometry pass**, and
  their captures are intact. Nothing shows the passes draw into the captured
  frames. Neither run reached gameplay: OCTOPATH TRAVELER II stopped at the
  intro narration and F.I.S.T. at a cutscene. The F.I.S.T. run did not hit
  the startup race of the 2026-11-09 record below.
- **The output limit refusal is not observed.** Its count stayed 0 in every
  run, and no run showed the counter firing, so these runs do not show the
  refusal working in a title. A forced run with a lowered limit exercises
  the branch (`docs/bringup/cp-gpu-sync-chain.md`, output cap record).

## Command-processor submission ring at 32 slots (2026-11-10)

`b7af968cb` raises `CommandProcessorSubmissionSlots::SlotCount` from 8 to 32
for every command processor, with the transient snapshot pool at one
recording per slot and retention kept at 256 MiB. In `PPSA21567 - ASTRO
BOT` 8 slots filled while one long submission ran. One run each of five
other titles on the generic route, covering this change and `b6b1acb58`:
all exit 0 at the interactive frontier with healthy captures; frames per
window and peak resident memory are in `docs/titles/robot-platformer.md`
(DREDGE 6.5 % fewer frames, not repeated). `PPSA06084 - Superliminal`
playable-regression exited 3 (no visual baseline on this host, scene
checkpoint and action response failed, input gates passed).

## Buffer fills with awkward sizes cost host time in the Intel driver (2026-11-10, fixed)

Mesa 26.2.6 (Intel, Xe) records `vkCmdFillBuffer` as a 2D surface and finds
its width by testing each candidate divisor of the element count in turn; a
count with a large prime factor costs one division per candidate. In
`PPSA21567 - ASTRO BOT` the geometry segment fill took 16.2 % of the
graphics command-processor thread. Since `b6b1acb58` explicit-size fills go through
`VulkanCmdFillBuffer` (body in whole 64 KiB, about one division per 64 KiB;
tail below 16384 words, one row); the driver search then left the profile.
The guest fill in `GraphicsRenderAttachments.cpp` still calls the driver
directly with a guest-controlled size. Evidence is in
`docs/titles/robot-platformer.md`.

## Command-processor counters are summed thread time (2026-11-10)

The graphics ring and each compute pipe have their own `CommandProcessor`,
and each runs on its own thread. The `kyty_agent` performance counters
`command_processor_run_ns`, `dispatch_processor_ns` and `fence_wait_ns` add
up all of them, so with compute pipes active they can exceed wall time. They
are not serial frame time and do not show how much of a frame one processor
takes. `88c21e1b9` stopped the run counter from counting nested indirect
buffers twice; the evidence and the 1.06 ratio measured in the dunes are in
`docs/titles/robot-platformer.md`.

## Geometry segments on other titles (2026-11-09)

The change in `59e3640cf` (geometry passes batched into compute segments, see
`docs/titles/robot-platformer.md`) touches every command-buffer recording.
Intel Arc A770, Mesa 26.2.6 (ANV, xe), Linux 7.2.14. Executable: `59e3640cf`
on `40d8c109f`, Release without link-time optimisation. One strict 125 s run
per title on `scripts/input/reach_first_gameplay.pad`, 60 fps cap,
`PrintfDirection = Silent`, native captures at 60 and 115 s; the 60-115 s
window is reported.

| Title | Exit | Reached | Window |
| --- | --- | --- | --- |
| `PPSA28311 - Absolum` | 0 | a combat level | 39.1 fps, 346 draws per frame |
| `PPSA09076 - DREDGE` | 0 | sailing | 32.9 fps, 1,201 draws per frame |
| `PPSA09809 - OCTOPATH TRAVELER II` | 0 | the traveler selection map | 59.9 fps |
| `PPSA21402 - Balatro` | 0 | the run-info panel, as the reference run | 60.0 fps |
| `PPSA03969 - F.I.S.T.: Forged In Shadow Torch` | SIGSEGV at about 9 s | 11 flips and 32 draws before the fault | - |

- **Captures.** No corruption in any capture. Balatro matches a run of
  `26be1584d`, and DREDGE shows the same town as an earlier run.
  OCTOPATH TRAVELER II gets further than the `254ea0313` reference run,
  which stopped on a black loading screen.
- **Absolum against the base.** `40d8c109f` built clean in the same
  directory ran 38.9 fps in the same window, against 39.1 with the change.
  It was at the camp at 115 s while the change's run was in a level, so the
  two windows cover different scenes. The 58.1 fps of an earlier
  `26be1584d` run was not the build configuration: with link-time
  optimisation on both, `26be1584d` ran 48.6 fps and `657613887` 36.4 fps.
  Most of the gap was the vertex container search added in `51e107dbf`,
  fixed in `799fb76fd` (see `docs/titles/beat-em-up.md`).
- **OCTOPATH TRAVELER II** reported one `gfx_storage_frontier` event at
  20.6 s (`src=metadata r=code_unavailable st=8 f=64 ds=22c`). Runs of the
  same title at `38d8a8e53` on 2026-10-31 reported the identical message, so
  it predates the change.
- **F.I.S.T.** The fault has the signature of the recorded startup race
  (`docs/titles/mechanical-fist-platformer.md`): the guest locks a mutex at
  offset 0x58 of a null object, and the fault lands in `PthreadMutexLock` →
  `PthreadStaticObjects::CreateObject`. The address was matched offline from
  the crash report's return address. The record places that fault at 26-32 s;
  this run hit it at about 9 s. It is not attributed by a base run. A rerun
  under a debugger (which the record says passes more often) did not fault
  and reached the title menu by 60 s, where it stayed, so F.I.S.T. is not
  verified past the menu with this change.
- **Limits.** Nothing shows that Absolum, DREDGE, OCTOPATH TRAVELER II or
  Balatro recorded a geometry pass in these runs; the segment counters were
  temporary and not built into this executable. The inline branches for a
  geometry pipeline that writes guest memory and for a spent chunk budget
  did not run in `PPSA21567 - Astro Bot` either.
- **Playable gates.** `kyty_agent playable-regression` on
  `PPSA06084 - Superliminal` gave the same result in all 15 gates as the
  2026-10-31 run: 10 pass, and `visual_compare` (no baseline),
  `scene_checkpoint` and `action_response` (no external checkpoint),
  `input_sequence_complete` and `input_delivered` (tap and clear sequence)
  fail as they did then. Exit 3 both times.

## Street scene of `PPSA03524 - Grand Theft Auto: San Andreas – The Definitive Edition`: recycled-memory links, reloaded V#s, gather4 lanes and wave64 LDS order (2026-11-05)

Eight general fixes took the title from the dark, dithered street of the previous record to a street frame in
colour, without the dot grid that covered the whole image. Every run below used Arc A770 (ANV, Mesa 26.2.5),
`KYTY_PRESENT_FPS_LIMIT=60`, `reach_first_gameplay.pad` and `INTEL_DEBUG=reemit`; see "Still open" for why.

- **Populated-page queries.** `SEEK_HOLE` walks to the end of a data run however far past the queried span it
  lies, so each of thousands of spans over a populated gigabyte rescanned the whole run: one guest-address
  preparation took 8-41 s while the title loaded. Data is now stepped one page per `SEEK_DATA` query; holes are
  still skipped in one query. A preparation over 1 GiB in 6.9k spans dropped from 12.3 s to 0.3 s.
- **Depth and stencil plane copies.** A plane copy staged the whole plane in one transient buffer. A 10240x2048
  16-bit plane (40 MiB) did not fit the 64 MiB per-command-buffer transient budget beside its other entries, which
  stopped the run when a dispatch stored into that depth image. Planes now move in bands of rows through a scratch
  of at most 16 MiB.
- **Recycled ranges over depth targets.** Two relations of recycled memory stopped the run as unknown:
  - a vertex buffer over two depth targets, one inside the buffer and one crossing its end. Every depth form that
    shares part of the buffer range is now linked; reclaiming the active depth target would discard GPU state.
  - a colour target at the base of a larger depth target that stays live. It is now a surface alias, like the
    crossing form; a depth target the colour target fully covers is still reclaimed.
- **Reinterpreted storage image behind a newer render target.** A dispatch bound the exact range of a render
  target, and a sample in another format read the storage image of the range through a reinterpreting view.
  Neither image was written back, so a raw copy of a filtered cube map read one constant every frame. The render
  target is now copied into the storage image when its writes or content are newer, then reinterpreted.
- **Reloaded V#s in a fused vertex front.** A fused ES/GS front reloaded a user-data V# register with a stream
  descriptor from a table before a buffer load. The front never ran the redefined-descriptor analysis, so those
  loads in the geometry compute pass read the bound constant buffer instead of the stream. The analysis now runs
  on the linked program, whose continuation branch keeps the scalar flow resolvable.
- **Gather4 under EXEC.** Gather4 returns four texels of the one channel DMASK selects, but the inactive-lane
  guard counted DMASK bits and kept only the first destination VGPR, so lanes outside EXEC lost the other three.
  All four are kept now.
- **Wave64 LDS order (the dot grid).** A grid of dark dots covered the whole street frame. It came from the
  temporal AA compute shader (`0x34df38ba`): 8x8 threads per group, one wave64 per group, lane = 8 * y + x, and no
  `S_BARRIER`. Each wave first stores a 12x12 depth tile and a 10x10 colour tile into LDS, then every lane reads
  the entries around its own pixel, most of them stored by other lanes.
  - Hardware contract: the LDS instructions of one wave execute in program order for all its active lanes, so
    the reads see every store of that wave without a barrier. Only another wave needs `S_BARRIER`.
  - Cause: the program passed the wave-width independence proof, so on the 32-wide host it ran one host
    invocation per guest lane (`native_equivalent_layout`, no required subgroup size). Those invocations are not
    ordered against each other, so a read could run before another lane's store and pick up a stale tile entry.
  - Evidence: the TAA output already held the grid while its colour, depth and velocity inputs were clean. The
    wrong pixels were the bottom-right 4x4 quadrant of each 8x8 group (lanes 36-39, 44-47, 52-55, 60-63), holding
    content from elsewhere.
  - Fix: the proof now rejects a program with an LDS read reachable from an LDS write with no `S_BARRIER` between
    them, and names the read's PC. `ds_swizzle`, `ds_bpermute` and the ADD_TID forms are not counted: the first two
    do not touch LDS, and ADD_TID accesses are already proven lane-private. Such a wave64 program keeps the split
    layout, whose parts meet after every DS instruction. When no split layout fits the dispatch, the per-lane
    route that remains (`native_equivalence_required`, `Shader.cpp`) now stops the run naming the shader and
    the read, instead of racing silently.
  - Isolated on 2026-11-06, two 120 s strict runs of the same build at frame 666-752 of the street: with the
    rejection, no grid; with the rejection turned off by a temporary switch and the gather4 fix kept, the grid
    over the whole frame again. The gather4 fix alone does not remove it. The run with the rejection reached the
    street without stopping, so no dispatch of this route in that run is left without a layout.
  - Unit tests `EmulatorComputeWaveNativeEquivalence.RejectsLdsReadAfterUnbarrieredWrite` (rejected at the read's
    PC) and `OrdersLdsReadAfterBarrier` (admitted). Translator version 215, geometry translator 99.

Excluded while localizing the grid: the motion-blur pass (tile velocities about 0), the flattened velocity target
(clean inside the view rectangle), the scene colour input (clean), the LDS allocation (512 dwords, enough for both
tiles), `V_CMPX` semantics (EXEC only, as in the ISA) and DS offsets (all offsets the shader uses are applied).

Still open in that title:
- **Device lost on Arc.** Without `INTEL_DEBUG=reemit`, 6 of 9 runs lost the device. The geometry pass records a
  compute dispatch and then its draw in the same host command buffer (`RecordGeometryPass`,
  `GraphicsRenderDraw.cpp`), which the rule of "A draw after a dispatch starts a new command buffer (2026-10-23)"
  does not cover: that rule splits only at guest dispatches. `reemit` avoided the same defect there; here it is a
  driver workaround used to reach the scene, not a fix. No change has been designed yet.
- **HUD placement.** The radar is drawn whole but about a third of its size, centred on the top-left corner of the
  3840x2160 video-out image, so three quarters of it are off-screen. Observed on 2026-11-06:
  - The HUD sprites are drawn straight into the video-out buffer by vertex shader `0x02000470414c97fa`. Its
    position is the constant-buffer matrix times one vertex attribute, and the matrix is a plain 3840x2160 pixel
    ortho (`1/1920`, `-1/1080`, translation `-1, 1`). Viewport, scissor and window offset are full-screen and 0.
  - The vertices themselves hold the radar around (0, 0): map tiles at (12, -42)-(60, 6), blips near (-33, -11),
    in the same buffer as subtitle glyphs at absolute positions near (1792, 1967). The GPU draws what the guest CPU
    wrote; the layout is wrong before any command reaches the GPU.
  - Excluded: the window-offset and scissor leads (trace of every draw of one street frame); the host window size
    (a run with `KYTY_SCREEN_WIDTH=3840 KYTY_SCREEN_HEIGHT=2160`); `sceVideoOutGetResolutionStatus` (the title does
    not import it); `sceVideoOutGetOutputStatus` (a temporary override reporting 4K with the whole 0x30-byte status
    zeroed changed nothing; the title's `attribute3` is 0, so a console reports 4K); the saved user settings
    (ordinary defaults, `ClassicRadar=False`).
  - Excluded as well: the HLE libc. A run with the package's own `sce_module/libc.prx` providing libc (only the
    HLE heap and `__cxa_atexit` left, confirmed by the HLE call log of a separate 25 s boot of the same binary and
    environment) reached the street with the radar still on the top-left corner.
    `sceSystemServiceGetDisplaySafeAreaInfo` returns ratio 1.0, the full-screen value two other implementations
    also return. No lead remains open; the next step is to find the guest code that writes the radar vertices and
    read where it takes the radar origin from.
- **Sparse dark specks** remain along foliage edges after the grid fix. Not attributed; a directional-light pixel
  shader (`0x7c3076`) that produces NaN is the first lead. Excluded: the NaN rules of `V_MIN/V_MAX_F32` and of
  the DX10 output clamp, which Kyty already follows (the non-NaN operand; NaN clamps to 0).
- **Speed:** 3.5-3.9 fps in the street with `reemit`, limited by the command processor. Measured on 2026-11-06
  (`perf-snapshot` over 20 s, and `perf record -e cycles:u` on the same window): about 4,800 draws per frame at
  51-55 us of CP time each (`draw_processor` 926 ms per second), so a frame takes about 245 ms. The CP thread's
  profile is flat: allocator calls about 8 %, mutexes about 7 %, the transient-buffer pool about 7 %, GPU memory
  lookups about 7 %, descriptor-set index and unindex about 4 %, ANV about 11 %. There are 6 GPU memory object
  creations and 3.7 uploads per draw, and 1,600 submits per second. 30 fps needs about 7 us per draw: no single
  change reaches it.
- **Guest `select` on sockets (fixed).** A guest thread called `select(129, readfds, ..., 1 s)` on socket 128.
  Kyty returned `EOPNOTSUPP` at once for any descriptor set, so the thread spun and took 47 % of all user-mode
  samples. `select` now polls the guest's sockets on the host with the timeout, and rewrites each FreeBSD `fd_set`
  (64-bit words) to the ready descriptors; a descriptor that is no socket fails with `EBADF`. After the fix the
  spinning thread is gone from the profile; the frame rate is unchanged, as the CP limits it. Without host
  sockets (Windows) the call still returns `EOPNOTSUPP`.
- **Windows host exceptions and the guest red zone (open risk).** Two other implementations rewrite guest
  functions that keep live data below RSP, including slots addressed through RBP, because a Windows host
  exception writes its frame under the guest RSP. Kyty has no such rewrite; on Linux the kernel skips the
  128-byte red zone before a signal frame. Not observed in Kyty yet; a random crash on Windows with a stack slot
  overwritten between two loads is the symptom to look for.
- **Known limits of the LDS fix:**
  - A guest wave32 dispatch that is not native-wave sensitive gets no required subgroup size, so a driver may
    compile it at SIMD16 and split one guest wave in two. Unverified lead.
  - Two lanes writing the same LDS word with no barrier between the writes are not reported.
- **Intermittent stop in the GPU memory tracker.** Three runs (two earlier ones and one on 2026-11-06) stopped while
  the street loaded with `!create_all_the_same` (`GpuMemoryCreate.cpp`): a new 128 KiB `StorageTexture` at the
  exact range of a live `RenderTexture` and covering a smaller, CPU-uploaded `Texture` that starts at the same
  address. The next run with the same build passed. Not localized; the relation of three objects of different
  types at one base is the lead.

Defect found in the regression set, not fixed (diagnostic path only): **native capture races the render thread over
an image's tracked layout.** With all eight changes, ANIMAL WELL stopped twice at
`EXIT_IF(... dst_image->layout != old_image_layout)` in `set_image_layout` (`Utils.cpp`).
- A temporary backtrace put it in `NativeCaptureFrame` (`Window.cpp`) → `UtilFillBuffer` → `UtilImageToBuffer`, on a
  3840x2160 video-out image. The tracked layout went from `TRANSFER_SRC_OPTIMAL`, set by the first transition, to
  `COLOR_ATTACHMENT_OPTIMAL` before the second, with no code in between: another thread rendered into the image.
- The same title ran 110 s without agent captures (49.8 fps), so the stop needs the capture. That path is
  unchanged by this work; the eight changes only shift timing.
- Direction: record the capture readback on the thread that owns the image's command recording, or hold that
  thread's lock across both transitions.

Verification: `kyty_unit_test` filters `EmulatorComputeWave*` (102 tests) and `*Image*:*Gather*:*Spirv*` (103 tests)
pass. Strict 110 s runs, Arc A770, translator 215 with a cold private SPIR-V cache, `KYTY_PRESENT_FPS_LIMIT=60`, one
title at a time, captures checked by eye: Balatro 59.9, Dead Cells 59.9, GRIS 59.1, Hollow Knight 59.9, Peppa Pig
59.5, Formula Retro Racing 59.5, DREDGE 26.4, Astro Bot 21.2 (title screen) fps; ANIMAL WELL 49.8 without captures
(see the defect above). The previous set (`cfefcbdfe`, before these eight changes) gave Balatro 59.9, ANIMAL WELL
38.2, Dead Cells 59.9, GRIS 53.0, Hollow Knight 59.9, Peppa Pig 58.4 and Formula 52.9 fps; DREDGE and Astro Bot
did not finish that run (exit 139 and 137). GTA itself has no same-settings base for speed.

## Layered depth passes, transport LDS, `image_sample_cd` over discard copies and textures over recycled depth slices (2026-11-05)

Four general gaps stopped `PPSA03524 - Grand Theft Auto: San Andreas – The Definitive Edition` after its loading
screen. With all four fixed, a warm strict run reaches the street with the player character (frame 769 of a 118 s
run). This is a scene reached, not a playable claim: see "Still open" below.

- **Layered depth-only passes.** A draw that exports a render-target index into a depth view of slices 0..5 used to
  stop at `layered depth rendering is not implemented`. Each slice stays its own `DepthStencilVulkanImage`, as
  before. A layered pass now renders into the slice array owned by slice 0 (`DepthStencilBufferGetSliceArray`).
  - Before the pass, each layer is copied in from its slice when the slice's content stamp differs, or cleared to
    `DB_DEPTH_CLEAR` when the slice was never written.
  - `CommandBuffer::CloseRenderPass` copies every layer back to its slice and gives each slice a new content stamp.
  - The framebuffer gets one layer per depth layer, with an n-layer dummy colour image.
  - Only the shape seen so far is accepted: no HTILE, no stencil, no MSAA, SLICE_START 0, and no colour
    attachments. Each other shape stops the run with its own message, as does a draw that samples the slices of
    the layered pass that renders them.
- **LDS of a transported pixel shader.** Fragment transport runs a pixel shader as compute. The LDS variable was
  declared by the guest stage, so the transported shade listed an undeclared `%lds` in its `OpEntryPoint`. ANV
  accepted the module, but the validation layer crashed on it. LDS is now declared by the host stage, as are the
  shader's types and interface. Translator version 210.
- **`image_sample_cd` proof over appended discard copies.** The SPIR-V generator appends one copy of a shared
  discard block for each further branch to it, after the guest code and at the same PCs. The quad-uniform gradient
  proof built its control-flow graph over the whole list and refused PCs that do not increase, so any coarse
  sample in a pixel shader with such a block stopped the run (`shader emitter missing ... ImageSampleCd`). The
  shader was a parallax ray march whose slopes come from quad broadcasts in WQM before the loop.
  - The proof now reads the guest code alone, and only when every appended instruction copies the guest
    instruction at its PC (same type and word).
  - New unit test `EmulatorImageGradientProof.ReadsTheGuestCodeWithoutAppendedDiscardCopies`.
- **A texture around recycled depth slices.** A 1024x1024 eleven-level BC texture (0xab000 bytes) was created over
  five consecutive 256x256 16-bit depth slices, 0x20000 bytes apart, all inside its range.
  The relation `DepthStencilBuffer IsContainedWithin Texture` stopped the run as unknown.
  - `GpuMemoryAllowsTextureOverDepthRange` already linked a texture equal to or inside a depth range, for the same
    reason: depth-tiled reads bind the depth image before any `Texture` is created, so a `Texture` there is a
    colour view of recycled memory, uploaded from guest bytes.
  - It now accepts a texture around a depth range as well, as the storage-texture rule already did. The unit test
    that asserted the opposite was updated. No record excluded this relation.

Still open in that title:
- **Driver pipeline compiles.** One warm run stalled at frame 619 on new pipelines (up to 6.5 s each, 33 s by
  108 s). The next run, with those pipelines in the Mesa cache, reached the street and presented about 3.5 frames
  per second while it was still compiling.
- **Severe visual corruption in the street.** The frame is dark and dithered blue, and the character's head is
  green.
  - Validation messages already present before these changes are the first leads:
    - `VUID-vkCmdDrawIndexed-imageLayout-00344`: a colour image is sampled while it is in
      `COLOR_ATTACHMENT_OPTIMAL`.
    - `VUID-vkCmdDrawIndexed-format-07753`: a BC1 sRGB descriptor is read as UINT.
  - These came from a 2-minute validation run that stopped during loading. Each layer message there was capped.
  - The same run also reported `pushConstants-offset-01796`, `BindPipeline-pipeline-parameter` (a destroyed
    descriptor set layout), `depthBoundsTestEnable-00598`, `pCode-08740` (demote to helper) and
    `maintenance4-06817`.
  - Not yet checked in the street scene.

Verification: `ctest` 108 tests, 107 passed, 1 skipped (`PairedWave64`, as on main). Strict 110 s runs, with
foreign CPU logged and no foreign load: Balatro 59.8, ANIMAL WELL 59.0, Dead Cells 59.9, GRIS 59.5, Hollow Knight
59.9, Peppa Pig 59.3 fps. DREDGE 29.7 fps (32.4 on the previous record, same scene). Formula Retro Racing first gave
50.9 fps with a cold translator 210 SPIR-V cache, then 59.9 warm. Astro Bot, warm, same scene after the save menu:
18.8 and 19.1 fps on `74ca64882`, 18.9 on the LDS commit alone, against one run of 20.8 on `24d2e119f`.
- Astro Bot draws no transported pixel shader (`transport=0` in all four logs), so the LDS change does not run
  there. The other three changes reach it only through the translator version. The 8 % gap is unexplained and
  rests on one base run; it is recorded, not attributed.

## Buffer format decode by table: driver compile cost cut; layered depth is the next stop (2026-11-05)

Typed buffer loads (`BUFFER_LOAD_FORMAT_*`) of Gen5 shaders call `gen5_buffer_format_decode`, which used to be an
`OpSwitch` over the 61 decodable formats with a converted body per format: 745 SPIR-V instructions. Drivers inline
every call. A vertex shader of `PPSA03524 - Grand Theft Auto: San Andreas – The Definitive Edition` makes 48 such
calls, so about 35.8k of its 73.6k inlined instructions were this one switch. That is what kept the title on its
loading screen: draws continued, but each new graphics pipeline took 1.7-15 s in the driver.

- **Measurement before the fix.** Two cold runs, each with an empty Kyty pipeline cache, an empty private SPIR-V
  cache and `MESA_SHADER_CACHE_DISABLE=true`. A temporary diagnostic emptied the switch for one arm, so that arm's
  output was wrong; it served only to time the compiles.
  - With the switch: 182 graphics pipelines in 33.3 s by 90 s, the slowest 1.85 s.
  - Without it: 198 in 4.0 s by 60 s, the slowest 0.29 s.
- **The fix.** Each format is now one word of a 128-entry constant table, indexed by the V# FORMAT field: the
  four channel widths in 6-bit fields and the number format at bit 24. In every format, channel offsets are the
  prefix sums of the widths, and a word of zero marks a format that does not decode.
  - The decode extracts each channel with `OpBitFieldUExtract`/`OpBitFieldSExtract`, computes each number
    format's conversion, and selects one. `gen5_buffer_format_bytes` reads its size from the same table.
  - The table goes through a Function copy, so drivers lower it to constant data instead of a compare ladder.
  - Unorm and snorm multiply by the reciprocal of the largest code, selected by width, as drivers lowered the
    old constant division. 11- and 10-bit floats shift into a half, as before.
  - Translator version 209.
- **Equivalence on two drivers.** A scratch harness ran both decoders on the GPU over 143,360 records: all 128
  FORMAT values (the 61 decodable ones and every gap) × 80 element patterns × 14 descriptor words.
  - The patterns include zero, all ones, the 8- and 16-bit snorm minimum, half denormals, infinities and NaN,
    11- and 10-bit float specials, and random words. The descriptor words cover all eight DST_SEL values on every
    channel and random words.
  - Arc A770 (ANV) and RADV (Raphael iGPU) both returned identical bits for all 716,800 values.
  - A first version that divided at run time differed by 1-2 ulp on 8-bit unorm, which is why the reciprocal is
    selected rather than computed.
- **After the fix, same cold setup.** 391 pipelines in 25.8 s by 90 s, the slowest 0.94 s: 66 ms per pipeline
  instead of 183 ms.

Next stop (implemented in the record above): with the shader caches warm, the title gets past the pipelines it compiled before and stops
at `layered depth rendering is not implemented: slices 0..5` (`GraphicsRenderAttachments.cpp:1485`).
- The draw exports a render-target index (`PA_CL_VS_OUT_CNTL.USE_VTX_RENDER_TARGET_INDX`) into a six-slice depth
  view. That is consistent with rendering a cube shadow map in one pass.
- Kyty keeps each rendered depth slice as its own image, and assembles depth arrays only to sample them
  (`GraphicsRenderDepthSliceArray`).
- **Direction:** render a layered pass into such an array, copy the slices in before the pass, and copy them back
  afterwards. HTILE and clear state need the same per-slice treatment.

Validation: `ctest` 108 tests, 107 passed, 1 skipped (`KytyShaderComputeIntegration.PairedWave64`, as on main).
Strict 110 s runs with translator 209 and `KYTY_PRESENT_FPS_LIMIT=60`, one title at a time, each in its usual state:
Balatro 59.8, ANIMAL WELL 59.9, Dead Cells 59.9, GRIS 59.5, Hollow Knight 58.1, Peppa Pig 59.3 and Formula Retro
Racing 59.8 fps.
- In that set DREDGE gave 26.9 fps and Astro Bot 12.2, against 30.6 and 15.3 on translator 208. Foreign CPU was
  not logged during the set. During one DREDGE rerun a foreign process used about 365 % CPU, and that rerun gave
  24.7 fps.
- On a quiet host, with foreign CPU logged every 10 s and nothing above 5 %, the same warm runs gave DREDGE
  32.4 fps and Astro Bot 21.4 fps. The drop did not reproduce there, so the table decode is not shown to slow
  these titles.


## Fragment transport clears and uncompressed exports, from `PPSA03524 - Grand Theft Auto: San Andreas – The Definitive Edition` (2026-11-05)

The title (UE4, 01.007.000) runs a pixel shader whose scalar written under divergent control flow is read
after the join (`pc=0x4ca4`). The native path refuses it, so it goes through fragment transport. Three general
transport gaps stopped the run, in this order:

- **A transported draw into a pass that clears on begin.** Transport begins the framebuffer pass once per
  capture and once per resolve, per band. A clear on begin would erase the bands already resolved, so this
  used to stop at `GraphicsRenderPipeline.cpp:1583`. An empty pass now applies the clear once, and the
  transport passes use a framebuffer that loads the cleared targets. A depth target that clears on every
  begin (depth clear enable) still stops, with its own message.
- **Uncompressed exports in the compute shade.** The per-lane export emitter read every export as COMPR
  half pairs, and `Target()` knew only the COMPR MRT formats. An uncompressed 32-bit export then fell back
  to the graphics emitter, whose output-variable store is invalid in a compute shader: `spirv-val` reported
  an undefined id, and pipeline creation failed with `VK_ERROR_UNKNOWN` (-13) on a 229k-word shade.
  Uncompressed exports (EXP `COMPR` clear) now bitcast each source VGPR. The full-format MRT0-7 exports map
  to their targets. An export the emitter refuses fails translation explicitly instead of producing invalid
  SPIR-V. COMPR exports keep their old path, so titles that already ran through transport see no change.
  Translator version 208.

Frontier after these fixes (Linux, Arc A770, Mesa 26.2.5, strict runs of up to 118 s, 60 fps present
limit, private shader cache, `reach_first_gameplay.pad`): the title boots, plays its intro and reaches the
loading screen with the character artwork at about 30 fps. It then shows the same frame for tens of
seconds. The guest is not waiting: draws keep going and presents stop, because the command processor is
inside driver pipeline creation.
- In one run, between 60 and 78 s there were 4272 draws and 1 present, and 8 new graphics pipelines took
  14.0 s to create (about 1.75 s each).
- In another, 10 pipelines took 22 s between 60 and 85 s (the slowest 5.6 s), and 10 of them needed new
  SPIR-V. The private cache was still filling.

This is the cost class of the large pinned kernels recorded for `PPSA05496 - Builder's Journey` and
`PPSA21567 - Astro Bot`. Gameplay was not reached, so nothing is claimed about it.

Open, not fixed: the render engine resets intermittently (`Timedout job`, `vkWaitForFences` -4 after about
610-690 ms).
- **Rate:** 4 of 9 runs, 2 of them under gdb, between about 45 and 100 s.
- **Where it stops:** each devcoredump stops at the CS stall `PIPE_CONTROL` after an ordinary run of
  draws, at a different draw each time.
- **Kernel hashes:** the only kernel common to all three dumps compared is the first, depth-only draw of
  every batch.
- **Loops:** the only loops in the pending vertex kernels are the bounded GDA binary search (see the
  `PPSA03969 - F.I.S.T.` hang record).
- **No single culprit:** no shader loop or single draw explains it, and it matches that record's
  unexplained reset.
- **Ruled out:** the non-fatal `gfx_storage_frontier` (`code_unavailable`) warnings this title raises from
  about 47 s. They report a descriptor policy that stays bound with robust access, not an unresolved
  binding.

Validation: `ctest` 108 tests, 107 passed, 1 skipped (`KytyShaderComputeIntegration.PairedWave64`, as on
main). The regression set was not rerun. Before this change, every path it touches stopped the run
(clearing transport pass, uncompressed or full-format exports), and COMPR exports keep their code.

## Bring-up contracts from `PPSA05496 - Builder's Journey`: formats, sample_l addresses, quiesce hold (2026-11-05)

`PPSA05496 - Builder's Journey` (Unity 2021.2) is a local dump without `sce_sys/param.json` and without six of
its `sce_module` libraries; the run below borrowed them from another title's dump (a different SDK
version), so its later failures are leads, not evidence about this title. Each stop was a general contract
gap, fixed in the shared path:

- **Loader.** `kyty_load_addcont` no longer stops a title that declares no title id: no add-on content can
  match it, and a package source given for it is reported invalid. A program path that does not resolve to
  a host file inside its mount (a malformed path, or a link leaving the mount) now names the path instead
  of failing later as "guest path is empty".
- **Render targets.** 32_32 FLOAT and 16_16 UNORM colour targets map to `R32G32_SFLOAT` and `R16G16_UNORM`,
  with COMP_SWAP 0 and 1 like the other two-channel formats.
- **`image_sample_l` on 3D and 2D-array T#.** RDNA2 ISA table 43 addresses DIM 2 (3D) and DIM 5 (2D array)
  as x, y, z/slice, LOD for every DMASK. The decoder read three addresses for DMASK 0x7, 0xB and 0xF, so the
  LOD came from the slice and an NSA fourth address was lost (an assert in the operand reader). Both DIMs now
  use the 4-address DMASK form and its emitter, which samples the bound 3D or 2D-array view; a single-layer
  2D-array view bound as 2D samples its only slice.
- **Thin 3D mip chains.** A tile-27 volume with a mip chain is uploaded level by level from the 2D-array
  layout of its slices; other volume tilings with mips stay refused.
- **R_X 2D arrays with 2-byte elements** (16_FLOAT) use the 64 KB render-target layout like 1, 4 and 8 bytes.
- **`tbuffer_load_format_x`** reads the first component of a wider float element (formats 64, 74, 77), as XY
  and XYZ already did.
- **`v_mad_i32_i24`** (VOP3 0x142) is decoded: sign-extended 24-bit operands, low 32 bits of the product plus
  src2. **`v_cmp_eq_i64` / `v_cmp_ne_i64`** decode to the 64-bit equality compares: equality does not depend
  on the sign. The ordered signed 64-bit compares stay refused.
- **Duplicate SPIR-V ids from negated absolute sources.** With neg and abs on two operands of one instruction
  the temporaries were named by instruction index, so both operands defined the same id and pipeline creation
  failed (`VK_ERROR_UNKNOWN`). They are named per result now. Test:
  `EmulatorShaderGetpc.NegatedAbsoluteSourcesKeepDistinctTemporaries`.
- **Sampler operation of a bound T# merged reloaded descriptors.** The post-pass that classifies each bound
  read-only texture (regular, depth reference or mixed) scanned every image instruction naming the T#'s
  SGPRs, including ones after the shader had reloaded those SGPRs with other descriptors. A pixel shader
  that reuses `s[0:7]` for many textures was classified "mixed" on its bound 3D texture and stopped the run.
  The pass now counts only reads through registers still holding the bound value, as the binding pass
  already did.
- **Quiesce against a parked ring deadlocked.** `Gpu::RunQuiesced` drains the rings to idle while holding the
  submission admission gate. A graphics or async ring parked on a wait whose producer is a submission or
  host store behind that gate never goes idle, so the quiesce and the producer waited on each other. A
  quiesce now counts a ring parked with its decode released as drained, and the ring does not resume decode
  until the quiesce's action finishes (`GraphicsRing::HoldParkedDecode`).

Open, recorded here:
- The compute ring parks in `ComputeRing::ThreadRun` (`WaitForSuspendedRun`, `GraphicsRun.cpp`) and is
  drained by `ComputeRing::WaitForIdle` without the hold; the same deadlock is possible there. Not observed.
- The compute write-only storage-image pass (`AnalyzeShaderDirectImageUse` in the compute usage pass of
  `Shader.cpp`) still scans without entry values; a reload can only make it report reads, which is the safe
  direction.
- Builder's Journey frontier: about 93 presents in the first 6 s, then the render thread spends more than
  90 s in `vkCreateComputePipelines` for a fragment-transport shade pipeline of 341k SPIR-V words pinned to
  `requiredSubgroupSize` 32 (Arc A770, Mesa 26.2.5); the run never finished it. A smaller shade pipeline of
  the same title (255k words) was already in the driver cache. Same cost class as the pinned-32 kernels of
  `PPSA21567 - Astro Bot` (SIMD32 spills); direction: let spanned waves run at the driver's width. No capture was taken
  before the stall, so nothing is claimed about what renders.

Validation: Linux, Intel Arc A770, Mesa 26.2.5, strict 110 s runs with a 60 fps present limit and a private
shader cache, host shared with a foreign process. `PPSA21402 - Balatro` (59.8 fps), `PPSA22520 - ANIMAL WELL`
(59.8), `PPSA15552 - Dead Cells` (59.9), `PPSA09804 - GRIS` (59.5), `PPSA34971 - Hollow Knight` (59.9),
`PPSA03706 - My Friend Peppa Pig` (59.4) and `PPSA17189 - Formula Retro Racing` (59.6) reached their usual
states. `PPSA09076 - DREDGE` held 30.6 fps docked at its first town: the title had saved there, and the scripted
route does not undock, so the figure is not comparable with the 34 fps measured at sea. `PPSA21567 - Astro Bot`,
same scene and host load, warm caches: 17.4 fps for the previous head and 18.1 fps with these changes. ANIMAL WELL
stopped once on the intermittent image-layout tracker fatal recorded in the graphics handoff; the rerun was
clean. `ctest`: 108 tests, 107 passed, 1 skipped.

## Format stores, two-channel ALT targets and LDS loads fixed; PC clear-state defaults excluded (2026-11-05)

Contract defects found while reviewing outside proposals. Three are fixed in the general path; none was
traced to a failure in a local title, and the strict set below shows they do not regress the working ones.
The fourth proposal, the PC clear-state table, broke a working title and is excluded.

- **Narrow formatted buffer stores were dropped without a report.** `buffer_store_format_x/xy/xyzw` on Gen5
  matched only the legacy data-format numbers (20, 22, 36, 39), so every other V# format wrote nothing.
  `ShaderSpirvBufferFormat.cpp` now encodes every format of the Gen5 buffer-format table (RDNA2 ISA table
  47), applying the V# DST_SEL in reverse (ISA table 31), and writes the element through byte-masked
  dwords: full dwords with a plain store, partial dwords with an atomic AND/OR pair so neighbouring bytes
  owned by other lanes survive. NumRecords 0 and out-of-range writes store nothing (ISA table 35).
  - Evidence for integer truncation: `BUFFER_STORE_BYTE` is defined as a store through format 8_UINT of
    the low bits. Unsourced and open to falsification by a capture: round-to-nearest-even for UNORM/SNORM,
    clamping for USCALED/SSCALED, 11/10-bit floats through a half-float conversion (double rounding, a
    negative stores 0), and 0 for a memory channel no data component selects.
  - Validated with `spirv-val` only (`EmulatorShaderGetpc.FormatStoresEncodeDescriptorFormat`); no host
    test runs the encoder on a GPU.
- **Two-channel colour targets with COMP_SWAP 1 stopped the run.** In the ALT swap an 8_8, 16_16 or 32_32
  target stores export X in channel 0 and W in channel 1 (the published Linux AMD driver's colour-swap
  table: `X__Y` selects SWAP_ALT for two channels). No host format orders channels that way, so
  `HW::Context::SetColorInfo` marks the target with `kColorExportOrderTwoChannelAlt`; the pixel export
  (`ShaderColorExportSourceComponent`) and the colour write mask move W into the second channel, and
  `ResolveRenderTextureFormat` maps 8_8 UNORM and 16_16 FLOAT/UINT with order 1 to their plain two-channel
  formats. Open: with blending enabled the host blends channel 1 with the colour equation, while the
  guest blends W with the alpha equation; a target with distinct alpha blend state is not remapped.
- **`buffer_load_dword` with LDS=1 was refused.** RDNA2 ISA 8.1.9: the dword goes to LDS at
  `M0[15:0] + OFFSET + TIDinWave * 4` and VDATA is not written. The MUBUF decoder now gives that form a
  null destination, the lowering preconditions admit it for `buffer_load_dword` only, and compute shaders
  with an LDS allocation store the loaded value through the shared `%lds` array, exec- and bounds-gated
  like `ds_*_addtid_b32`. Other opcodes with LDS set, legacy encodings and shaders without LDS still
  refuse. Tests: `EmulatorShaderGetpc.LdsLoadWritesWorkgroupMemoryNotVdata` and the updated
  `EmulatorShaderLdsBounds` parser and rejection contracts.
- **Excluded: CLEAR_STATE feeding the gfx10 PC clear-state table.** `cp_op_clear_state` resets the context to
  zero. Feeding it the non-zero values AMD publishes with the amdgpu kernel driver (CB_TARGET_MASK, scissors,
  viewport ZMAX, PA_CL_CLIP_CNTL 0x00090000 and 33 more) removed every UI panel of `PPSA21402 - Balatro`
  (button backgrounds, side panel, tooltips) while text and cards still drew. Skipping single registers
  in strict runs pinned it on PA_CL_CLIP_CNTL: skipping that one register (DX_CLIP_SPACE_DEF and
  DX_LINEAR_ATTR_CLIP_ENA set) brings the panels back, skipping only the 16 viewport ZMAX values does not. The console's own
  clear-state values differ from the PC table in at least this register and have not been observed, so
  no value of that table is applied. Direction: take defaults from a console trace of the context
  right after CLEAR_STATE, not from the PC table.
- Not a defect: on the blind-select screen of `PPSA21402 - Balatro` the "Upcoming" buttons are barely
  legible. The game's Lua draws an inactive blind with a #666666 button, #888888 text at 60 % alpha and a
  50 % dark overlay over the whole panel; the captures match that.

Validation: Linux, Intel Arc A770, Mesa 26.2.5, strict 110 s runs with a 60 fps present limit, host shared
with a foreign CPU-heavy process. With all four changes, `PPSA22520 - ANIMAL WELL`, `PPSA15552 - Dead Cells`,
`PPSA09076 - DREDGE`, `PPSA17189 - Formula Retro Racing`, `PPSA09804 - GRIS`, `PPSA34971 - Hollow Knight` and
`PPSA03706 - My Friend Peppa Pig` reached their usual states (52-60 fps; DREDGE 34 fps). `PPSA21567 - Astro Bot`
only reached its warp with a cold shader cache (inconclusive). Balatro lost its panels, as above. With the clear-state change
removed, Balatro draws its panels again at 59.8 fps. `ctest`: 108 tests, 107 passed, 1 skipped.

### Outside proposals reviewed, not fixed (2026-11-05, open)

Leads from reviewing outside proposals against Kyty. Each was checked against the current code but not
reproduced in a local title; none is a fix to ship without evidence.

- Audio, NGS2: `Ngs2PatchVoice` refuses `destination_input != 0` (`AudioNgs2.cpp:2411`); the submixer
  routing parameters 0x20000006 and 0x20000002 are refused (`AudioNgs2.cpp:2316-2339`); sampler and custom
  filter parameter ids outside the known set are refused (`AudioNgs2.cpp:2219-2246`). Direction: implement
  each parameter from a guest trace of a title that sends it.
- Video, AvPlayer: a looping stream rewinds without posting a looping-back event
  (`AudioAvPlayer.cpp:748`); the event id is unknown.
- Shaders: mixed interpolation modes across inputs of one pixel shader are not distinguished
  (`ShaderSpirvOperands.cpp:445-514`); 32-bit UINT colour exports go through float outputs
  (`ShaderSpirvVector.cpp:481-580`); a compressed export with mode 7 into a non-UINT target stops the run
  (`ShaderSpirvVector.cpp:251`); `v_cvt_f32_f16` with a partial SDWA destination is refused
  (`ShaderSpirvF16.h:289-296`).
- Decoder gaps (RDNA2 ISA, not seen in a local title): SOPK 0x1B/0x1C (`s_subvector_loop_begin/end`,
  `ShaderParseSOPK.cpp:132`), VOP1 `v_frexp_exp_i32_f32`, `v_frexp_mant_f32`, `v_frexp_mant_f16`,
  `v_frexp_exp_i16_f16`, `v_sat_pk_u8_i16`, `v_cvt_norm_i16_f16`, `v_cvt_norm_u16_f16`
  (`ShaderParseVOP1.cpp:249-293`).
- Point-list draws never write `PointSize`. `GraphicsRenderDraw.cpp:1060` maps prim type 1 to
  `VK_PRIMITIVE_TOPOLOGY_POINT_LIST`; `PointSize` is declared (`ShaderSpirvGenerator.cpp:1098`) but no stage
  stores it, so the host point size is undefined. The guest takes it from PA_SU_POINT_SIZE, or from the
  vertex export when PA_CL_VS_OUT_CNTL selects it. Direction: store that size in the last vertex stage.
- Without `VK_EXT_depth_range_unrestricted` the viewport depth range is clamped to [0,1]
  (`GraphicsState.cpp:241-245`). In GL clip space with ZSCALE 1 and ZOFFSET 0 the console writes the clamped
  raw z, while the host writes 0.5 z + 0.5. Depth order is kept, but stored values differ for anything that
  reads depth back. Direction: remap z in the vertex stage when the range does not fit.
- The pixel ancillary VGPR carries only the render-target index (`ShaderSpirvInterpolation.cpp:101-115`); the
  primitive type (bits 0-1) and sample index read zero.
- Zero-stride V# fetches ignore OOB_SELECT: the unbound V# path checks them as raw bytes against NUM_RECORDS
  (`ShaderSpirvBuffer.cpp:560-567`).
- dma-buf imports are preferred whenever the import call succeeds (`GuestDeviceAddress.cpp:674-678`).
  CPU/GPU coherence of the import is not probed, and an outside measurement reports stale CPU reads on Intel
  under Linux.
- `UnpackHalf2x16` paths outside native-half shaders get no `DenormPreserve 16`
  (`ShaderSpirvGenerator.cpp:753-760`). It matters only on a driver that flushes f16 denormals by default.
- libkernel and libc exports not registered: POSIX `truncate` (only `sceKernelTruncate` is),
  `pthread_condattr_setpshared`, `fchown`, `nmount`, `telldir`, `seekdir`. None of the 32 local titles imports
  any of them (a byte search of every eboot and bundled module for each NID; a NID every title imports was
  found in 30 as the positive control), so none was added. `select` on a regular file returns EOPNOTSUPP
  (`Network.cpp`, `NetSelect`).
- Colour targets in format 8_8 with NUMBER_UINT have no host format (`ResolveRenderTextureFormat`,
  `RenderTexture.cpp`). The table entry is `VK_FORMAT_R8G8_UINT`, but how a UINT export narrows to 8 bits is
  not sourced, and no local title is known to reach it.
- Not applicable to Kyty: fused-EU sampler handle sharing on Intel Gfx12. Each image and sampler index
  resolves to one slot per binding, either a user-data T# or a recorded dynamic `s_load`
  (`ShaderFindImageSampledTextureDescriptor`, `ShaderResources.cpp:35-70`), so it is uniform across the
  workgroups of a dispatch. WRITE_DATA with DST_SEL 3 still performs the write after its warning.

#### Stencil logic ops (2026-11-05, fixed)

DB_STENCIL_CONTROL ops 0x0a-0x0f (AND, OR, XOR, NAND, NOR, XNOR with STENCILOPVAL; AMD's published gfx10.3
register set and its extended stencil-op extension) fell through to `VK_STENCIL_OP_KEEP` with a debug-only
log. Vulkan has no logic stencil ops, so `get_stencil_op` (`GraphicsRenderDescriptor.cpp`) now picks the
Vulkan op and the bits it may write: AND is ZERO on ~opval, OR is REPLACE on opval with reference
testval | opval, XOR is INVERT on opval, XNOR is INVERT on ~opval. NAND and NOR are exact only when opval
covers none or all of the write mask. `get_stencil_state` narrows the shared write mask, and returns false with a
warning when a case is not exact:
- NAND or NOR with a partial opval: the op is KEEP, as before;
- ops of one face that need different masks: the narrowing ops become KEEP, so the others keep their mask;
- an OR whose reference changes a compared bit.
Ops 0x00-0x09 are unchanged. Tests: `EmulatorStencilLogicOps.*`, which compares the guest result with the
host result for every stored value and opval under three write masks. It fails when the XOR mask is
inverted. Strict run of `PPSA21567 - Astro Bot` to the warp, with a temporary logger on: no logic op was used, so
no local title is known to change.

## Truncate, munmap, setenv and DMA copy contracts; Windows cancel; three proposals excluded (2026-11-05)

Host: Linux, Intel Arc A770, Mesa 26.2.5 (ANV), strict runs at the 60 fps present limit. Each fix
below came from reviewing proposed changes against Kyty's own contract and evidence.

- **Truncate through a regular file returned ENOENT, fixed** (`source/emulator/src/Kernel/FileSystemSync.cpp`).
  A path whose parent is a regular file (`/dir/file/child`) is ENOTDIR under POSIX. The host name of
  such a path resolved empty, and the empty name read as an existing directory, so `KernelTruncate`
  returned EISDIR. It now walks the guest ancestors: the first one that exists decides ENOTDIR (a file)
  or ENOENT (a directory). Unit test `TruncateByPathShortensFileAndRejectsBadTargets`.
- **munmap of a length that is not a page multiple, fixed** (`source/emulator/src/Kernel/Memory.cpp`).
  The length is rounded up to the 16 KiB guest page, as a BSD kernel does, and an overflow of
  `vaddr + len` is EINVAL. The address check is unchanged. Unit test
  `EmulatorKernelMemory.MunmapRoundsLengthUpToGuestPage`; it fails without the fix.
- **Custom `R_DMA_DATA` copies used memcpy, fixed** (`source/emulator/src/Graphics/GraphicsRunOpParsers.cpp`).
  The ranges may overlap; it now uses memmove, which `IT_DMA_DATA` already did.
- **Guest `setenv` and host variables in `getenv`, fixed** (`source/emulator/src/Libs/LibCString.cpp`,
  `source/emulator/src/Libs/ProcessEnvironment.cpp`). `setenv` (NID `M4YYbSFfJ8g`) was not exported,
  so titles without their own libc resolved it to nothing; `getenv` fell back to the host process
  environment, so host variables such as `PATH` reached the guest. `setenv` now stores guest values
  (EINVAL for a null, empty or `=`-containing name, or a null value), and `getenv` reads only guest
  values and the environment passed in the libc start parameters. The test that asserted host `PATH` in the
  guest was removed: no documented contract backs it. Neither symbol is HLE-owned, so a title that ships
  its own libc keeps its own pair. Every runnable local title ships one; the only local title that
  imports `setenv` without it, `PPSA05496 - Builder's Journey`, is an incomplete dump with no
  `sce_sys/param.json` and no libc. It now boots with another title's modules (section "Bring-up contracts
  from `PPSA05496 - Builder's Journey`"), whose libc supplies `setenv`, so the new export is still covered
  by unit tests only.
- **Windows: acting on a thread cancel stopped the process, fixed** (`source/emulator/src/Kernel/Pthread.cpp`).
  winpthreads acts on a cancel with an SEH unwind, which cannot walk guest frames. On Windows
  `PthreadCancel` records the request and `PthreadTestcancel` leaves through `PthreadExit` when
  cancellation is enabled, with the `PTHREAD_CANCELED` value of the Linux build. Limit: a thread
  blocked in a host wait is not woken by the cancel. Linux keeps the host cancel. Not run on Windows
  here; the Windows CI builds it.

**Excluded:**

- **Ordering V_MIN/V_MAX/V_MED3_F32 by raw bits.** The RDNA2 ISA defines these by value comparison,
  and FP_DENORM single-precision mode 0 flushes input denormals; the common guest mode `0xc0` sets
  it. On hardware `max(+0, +denormal)` is therefore +0, while a bit ordering returns the denormal.
  The current lowering and its recorded limit stay ("Min and max", later in this file).
- **Backing off failed event-flag polls with host yields and sleeps.** `PPSA28311 - Absolum`, the
  only local title whose `eboot.bin` names the audio middleware the proposal targets (modules were not
  searched), stayed under 262,144 failed zero-timeout polls in 100 s from boot to gameplay, under
  2,700 per second against the hundreds of thousands per second the proposal addresses (temporary
  counter that logged once per 262,144 failures, not committed). No spinning poll loop was measured,
  so a host sleep would add latency with no measured gain.
- **Synthetic unwind tables for guest modules on Windows.** One frame shape per module is invented:
  guest code ships no unwind data and does not keep a frame pointer in every function. Kyty leaves
  guest frames by jumping back to the native entry frame instead (record "Windows strict sweep").
**Open lead, not ported and not measured:**

- **Select-guarded buffer loads.** The proposal targets pipeline build time on another
  vendor and is off by default there. On Arc, the heavy-shader build time measured earlier is
  register allocation and spills, which depend on the subgroup size (record "Astro compile split").
  Loads through a runtime descriptor read the guest address, not a robust binding, so running them
  unconditionally could fault; a port must keep their branch. Open lead: it needs a cold-cache
  build-time A/B on the same shaders before it ships.

**Validation.** `ctest --no-tests=error`: 108 tests, 107 passed, 1 skipped
(`KytyShaderComputeIntegration.PairedWave64`, skipped before as well), including the architecture,
archive DAG and host-shader gates. Strict runs of about 110 s each: `PPSA28311 - Absolum` gameplay
at 39 fps (binary with the env-gated poll counter; 37.3-40.3 fps recorded for that area on 2026-11-01), `PPSA15552 - Dead Cells` and `PPSA21402 - Balatro` gameplay at 59.9 fps,
`PPSA34971 - Hollow Knight: Voidheart Edition` at the display-scale screen where its scripted route
ends, as before these changes. No title in the local set exercises truncate through a file, an
unaligned munmap length or an overlapping custom DMA copy, so those fixes are covered by unit tests only.

**Linux impact of the Windows fixes on this branch.** Every line those commits compile on Linux was
reviewed with the Windows-only blocks stripped. Those lines are equivalent (calling convention macro,
`strtoll`, path conversion, stack-range checks that are no-ops on Linux, the lock helpers that call
pthread directly) or extend support: storage format 69 used to stop the run, and the pipeline cache
lock is held only around creation, with the checkpoint deferring on `try_lock`.

## Windows collector context requests, host lock waits, FFmpeg, SysV exports, scanf and reserves (2026-11-04)

Host: Windows 11, Intel Arc A770, driver 32.0.101.9150, MinGW UCRT build, strict runs at the
60 fps present limit. `PPSA09804 - GRIS` stayed black at 2 presents; each item below was the
next stop on the way to its title menu.

- **Context requests were never delivered on Windows, fixed**
  (`source/emulator/src/Kernel/PthreadContext.cpp`).
  - Observed: GRIS stopped at present 2. The IL2CPP collector stops the world through
    `KernelRaiseException(thread, 30)` (record "Collector context requests delivered only at safe
    points") and waits on its suspend semaphore for each thread's answer. On Windows
    `PthreadInstallContextHandler` returned false and `PthreadRaiseContext` returned OK without
    delivering, so the collector waited forever.
  - Fix: the Windows branch keeps the Linux contract (deliver only at a safe point, else retry
    with the same jittered delay). A delivery suspends the target, reads its context with
    `CONTEXT_EXCEPTION_REQUEST` and classifies the stop: guest code (`GuestCodeRanges`), or a
    host service inside a `PthreadInterruptibleScope` that will return by itself
    (`NtWaitForAlertByThreadId`, which `NtAlertThreadByThreadId` ends and its callers re-wait;
    `NtDelayExecution`; `NtWaitForSingleObject` with a timeout). It then queues a special user
    APC (`QueueUserAPC2`, `QUEUE_USER_APC_CALLBACK_DATA_CONTEXT`) that runs the guest handler
    with a FreeBSD-layout `SignalUcontext`. Any other stop re-arms a threadpool retry timer.
  - Probes behind the design (scratch programs, not committed): a special APC does not
    interrupt a non-alertable wait, it runs when the wait returns; its `CONTEXT` is built right
    below RSP, so in guest code it clobbered the SysV red zone on the 2nd delivery, and lowering
    RSP by 128 before queuing and restoring it in the APC gave 137 deliveries with no clobber.
    `NtWaitForSingleObject` keeps the timeout pointer in R8 (0 for an infinite wait).
  - Verified: `EmulatorKernelProcess` context tests now build and run on Windows
    (`ContextRequestsReachSleepingThreads`, `ContextRequestWaitsForSafePoint`,
    `ContextRequestReachesLockWaiter`, `ContextRequestInterruptsGuestCode` and the two
    `StoppedWaiter` tests, 6 of 6). GRIS passes present 2 and runs at 60 fps.
  - Limits: no target object check as on Linux; the handler runs on the interrupted stack, not
    on a separate trampoline stack; retries run at threadpool (millisecond) granularity.
- **Sub-millisecond sleeps did not sleep, fixed** (`source/lib/Core/src/Threads.cpp`).
  MinGW `std::this_thread::sleep_for(100us)` returns at once (1000 calls took 0.0 ms), so every
  guest `usleep` below 1 ms was a busy loop and a sleeping thread was never in a host service a
  context request could stop at. `SleepMicro`/`SleepNano` now wait on a thread-local
  high-resolution waitable timer with a bounded `WaitForSingleObject`.
- **Core mutexes on Windows use `CRITICAL_SECTION`/`CONDITION_VARIABLE` with GCC too**
  (`KYTY_WIN_CS`, `Threads.cpp`). The define was clang-only since a 2022 third-party update with
  no recorded reason; with GCC, Core locks went through winpthreads.
- **Contended host pthread locks are taken in 1 ms slices on Windows** (`Pthread.h`,
  `PthreadContext.cpp`, `PthreadMutex.cpp`, `PthreadRwlock.cpp`, `PthreadCond.cpp`). winpthreads
  blocks a contended `pthread_mutex`/`pthread_rwlock` (and `std::mutex`, `std::shared_mutex`) on
  an infinite event wait that nothing can interrupt. `PthreadLockHostMutex` and
  `PthreadLockHostRwlock{Shared,Exclusive}` loop the timed variants with 1 ms deadlines there, so
  a context request is delivered as a slice ends; other hosts lock directly.
  `ContextRequestReachesLockWaiter` failed before and passes with it.
- **FFmpeg was never linked on Windows, fixed** (`source/emulator/CMakeLists.txt`).
  - Observed: after the context fix GRIS stopped at about 30 s with
    `AJM batch rejected: Opus decoder is unavailable for the observed profile`
    (`AudioAjm.cpp`); the backend reported "FFmpeg is not available".
  - Cause: the FFmpeg `pkg_check_modules` block was inside `if (LINUX)`.
  - Fix: the block runs on every platform. A host without the FFmpeg `.pc` files still builds
    without it. Local setup used here: the FFmpeg 9.0.2 shared build from scoop
    (`ffmpeg-shared`) with hand-written `.pc` files on `PKG_CONFIG_PATH`; its `bin` must be on
    `PATH` when the emulator or the unit tests run.
  - Verified: GRIS reaches its title menu ("NEW GAME"), scored `healthy` by `kyty_agent score`,
    and ran a bounded 90 s strict run at 60 fps (4476 presents) without stopping.
  - Open: release packaging does not ship the FFmpeg DLLs; a Windows package built with FFmpeg
    must carry them and their license notice.
- **Local runs loaded another toolchain's `libwinpthread-1.dll` (host setup, not a code
  defect).** `fc_script.exe`, `kyty_unit_test.exe` and `kyty_agent.exe` import
  `libwinpthread-1.dll` and `libatomic-1.dll`. A build directory has no copy, so the loader takes
  the first one on `PATH`; from Git Bash that is Git's `/mingw64/bin`, not the toolchain the
  binary was built with. Under the `games-matrix` runner started from Git Bash, GRIS stopped
  every time (4 of 4) at present 2 with a guest read of `0x19` at the same guest RIP; started
  from PowerShell, or from Git Bash with the toolchain's DLLs copied next to the executables, it
  reached `interactive` (2 of 2). Environment, stdio, resolution and agent polling were each
  ruled out by a standalone run that did not stop. Sweeps and unit-test runs started from Git
  Bash before this point (including the earlier sweeps in these records) ran with Git's
  winpthreads. Release packages copy the toolchain's DLLs next to the executables and are not
  affected. Local setup: copy the toolchain's `libwinpthread-1.dll` and `libatomic-1.dll` into the
  build directory and `agent/`.
- **HLE exports without the SysV ABI, fixed** (`source/emulator/src/Libs/LibC.cpp`).
  26 exports registered with `LIB_FUNC` were defined without `KYTY_SYSV_ABI`: `c16rtomb`,
  `mbrtoc16`, the `std::filesystem` helpers (`c_fs_*`), `get_new_handler`, aligned and nothrow
  `new`/`delete`, the exception destructors and the `throw_*` helpers. On Linux the host ABI is
  SysV, so nothing showed; on Windows the guest's arguments arrived in the wrong registers (for
  example `c16rtomb('A')` returned -1), and an MS-ABI callee may write 32 bytes of home space
  above its return address, into guest frames. Found by
  `EmulatorLibcString.ResolvedC16ConversionsMatchFirmwareStateMachine`, which now passes; the
  unit tests' local declarations of these functions (`UnitTestEmulatorLibcString.cpp`,
  `UnitTestEmulatorLibcFilesystem.cpp`, `UnitTestEmulatorLibcHeap.cpp`) carried the same
  mismatch and now match the definitions. A scan of every `LIB_FUNC` target found no others.
- **`__chkstk` zeroed live guest frames, fixed** (`Thread::CommittedStackBelow`,
  `Threads.cpp`). MSVC-built host code writes a zero to every page from `NT_TIB.StackLimit` down
  to the new RSP. `VirtualQuery` reports like pages only from the queried page upward, so the
  recorded limit stopped at the top of the guest stack's committed run and the probe wrote into
  live guest frames. The limit now comes from scanning each allocation from its base.
- **Attribute copies dropped the stack on Windows, fixed** (`pthread_attr_copy`,
  `PthreadAttr.cpp`). `PthreadAttrInit` takes its stack size from the host pthread default, which
  is zero under winpthreads. The copy set the stack address before the size, and
  `PthreadAttrSetstackaddr` rejects a destination whose size is zero, so `PthreadAttrGet`
  returned EINVAL with a null address and a zero size. The IL2CPP collector reads its thread's
  stack base from that query and aborts with "Bad stack base in GC_register_my_thread" through
  the bundled libc's fatal stub, which then faults writing `fs:0x28`. Found in PPSA12544,
  PPSA28997 - God of War Sons of Sparta and PPSA34971 - Hollow Knight Voidheart Edition (the
  message resolved in each title's `Il2cppUserAssemblies.prx`). The copy now sets the size first.
  With the fix those three and PPSA24643 - The Messenger reach `interactive` in a strict
  `games-matrix` run. Still open: a fresh attribute reports a zero stack size on Windows and its
  guest stack is about 1 MiB smaller than on Linux, because the default still comes from the host.
- **Guest `scanf` destinations on Windows, fixed** (`c_sscanf`, `c_sscanf_s`, `c_fscanf`, `LibC.cpp`).
  The HLE builds a SysV `va_list` from the guest arguments. On Linux that is the host `va_list`; the
  Windows x64 `va_list` is a pointer to consecutive 8-byte slots, so the host `vsscanf` read the
  SysV header words as destination pointers. Guest `long` is 64-bit and the Windows host `long` is
  32-bit, so `%ld`/`%lx` also stored half of the value. On Windows the call now walks the format,
  reads one destination pointer per stored conversion in format order, rewrites a single `l`
  before an integer conversion to `ll`, and passes the pointers as an MS `va_list`; a positional
  (`$`) format or more than 128 destinations returns `EOF`. Covered by
  `EmulatorLibcString.ResolvedSscanfStoresGuestDestinationsInFormatOrder` (`%ld`, `%*s`, a `%[`
  scanset starting with `]`, `%lx`, `%n`), which runs on every host.
- **Reserving over a direct mapping failed on Windows, fixed** (`sys_virtual_decommit_guest_range`,
  `SysWindowsVirtual.cpp`; `DecommitGuestRange`, `VirtualMemory.cpp`). `KernelReserveVirtualRange`
  over part of a mapped direct range decommits that part first. `DecommitGuestRange` was Linux-only, so on Windows the reservation failed
  inside the reservation root that holds the committed private view (PPSA17221, seen at
  `0x23950000+0x2000000`). The Windows version decommits a range inside one private view under a
  write lease, splits the view record around it and keeps the range guest-owned; a range inside a
  section view is refused. With both fixes PPSA17221 and `PPSA02070 - Don't Starve Together`
  reach `interactive` in a strict `games-matrix` run, and
  `EmulatorKernelMemory.ReservingDirectMappingTailDecommitsIt` passes on Windows (50 of 53 in that
  suite; the other three are listed in "Windows host memory queries, mappings and test build").
- **Writable `16_16_16_16_UINT` images, fixed** (`VulkanImageFormat.cpp`, `ShaderSpirvImage.cpp`).
  Gen5 format 69 had a sampled format (`R16G16B16A16_UINT`) and no storage format, so a shader
  writing it stopped with "unsupported writable image format". It now has the exact `Rgba16ui`
  view, a core SPIR-V storage format (no `StorageImageExtendedFormats`), and Vulkan requires
  storage support for `R16G16B16A16_UINT`. Covered by
  `EmulatorGraphicsResources.EmitsAndValidatesExactHomogeneousUintStorageFormats`. PPSA03524,
  which is not in the Linux matrix, then stopped at `GraphicsRenderPipeline.cpp:1583` (fragment
  transport into a clearing pass), fixed since: see the 2026-11-05 transport record at the top.
- **Open, `PPSA03355 - Hades`: a texture upload sometimes copies into a NULL base** (`memcpy` of
  0x2000 bytes, guest return `eboot+0x308059`). Failed in 3 of 4 strict Windows runs at Warn
  logging; one run at Debug logging reached 60 s with the save dialog drawn. The record
  "Intermittent boot crashes on a NULL guest pointer" has the same copy failing intermittently on
  Linux.
  - From the disassembly only, not observed at run time: the destination comes from a texture
    wrapper (`eboot+0x31a8e0`) that asks the engine's GPU allocator (`eboot+0x315e00`) for memory
    from a pool chosen by size (below or above 128 KiB) and leaves the destination NULL when the
    allocator returns non-zero. With a pool set, the allocator tail-calls `eboot+0x314600`; where
    that pool takes its blocks (callbacks at `+0x598` and `+0x5a0` of the allocator object) was not
    followed. At boot the title maps 4 GiB, 256 MiB, 3 GiB and 64 MiB of direct memory, all `[Ok]`.
  - Excluded: a failed host commit or mapping (the matrix `child.log` captures the host
    `VirtualAlloc* failed` messages, as PPSA17221's runs show, and the failing Hades run has none;
    the Debug run has no `[Fail]` from the kernel memory calls), and coarse host sleeps
    (`SleepMicro` uses a high-resolution timer; the label manager polls every 100 us).
  - Not established: which allocator path returns the failure, and whether a pool fills because
    frees that wait on GPU completion lag behind the loader.
- **Open, `VK_ERROR_DEVICE_LOST` on Intel Windows still stops `PPSA22520 - ANIMAL WELL` (after
  18 presents, `interactive`) and `PPSA21567 - Astro Bot` (0 presents)** at
  `GraphicsRenderCommandBuffer.cpp:2776`. Disabling the host-pointer import is not a usable
  experiment: the guest device address shader is then refused explicitly
  (`GraphicsRenderDraw.cpp:1432`). Not tested: the extra descriptor set and per-draw rebind that
  GPU-assisted validation adds (Kyty rebinds only its own sets per draw, which is not equivalent).
  Not shipped: a memory barrier at the start of every command buffer that orders it after all earlier
  submissions on its queue. It was not shown to prevent the device loss, and on Linux (Arc A770, Mesa ANV,
  60 fps limit) it cut `PPSA21567 - Astro Bot` from 21.1 to 17.6 fps in the same scene after the save
  menu (one bounded run each, 2026-11-05). The guest device address lookup now bounds every table read
  by the entry count, and the table carries one zeroed entry past the directory; also not shown to
  prevent the device loss.
- **Open, order-dependent unit test:**
  `EmulatorGraphicsState.StorageTextureArrayDescriptorsAreViewsOfTheLiveArray`
  (`UnitTestEmulatorGraphicsState.cpp:6326`, `array.Equal(other_slice.params)`) fails when run alone
  and passes in the whole suite, so its result depends on state an earlier test leaves behind.
  Direction: find which global the storage texture comparison reads.
- **Excluded:** the red zone as the cause of the GRIS stall. The instrumented run recorded no access
  violation with a guest RIP; the stall was the undelivered context request above.
- **Unit tests** (per-suite runs, one process each, without
  `EmulatorTileDetile.GpuDiagnosticSubmissionLifecycleRetainsTimedOutSession`, which still stops
  with exit 65): 2508 passed, 29 failed, 170 skipped after the scanf, reserve and format 69 fixes
  (2503 passed and 33 failed before them). The failures are the suites already listed in "Windows
  host memory queries, mappings and test build"; `EmulatorLibcString`, `EmulatorLibcFilesystem`,
  `EmulatorFileSystemPath`, the `EmulatorLibcCxxLocale` thread tests and
  `EmulatorKernelMemory.ReservingDirectMappingTailDecommitsIt` no longer fail. One order-dependent
  test is listed above.
- **Strict sweep after these fixes** (`games-matrix --mode strict`, four batches of the 29 valid
  cases): 25 `interactive`. Not interactive: `PPSA22520 - ANIMAL WELL` and `PPSA21567 - Astro Bot`
  (device lost above), `PPSA01341 - Demon's Souls` (`controlled_timeout` at `video_initialized`, as
  on Linux) and PPSA03524 (fragment transport, above; not in the Linux matrix). `PPSA07393`, which
  crashes at boot in the Linux baseline, reached `interactive`. Hades reached `interactive` with
  3103 presents in this sweep after the 3 failing runs above. Gates:
  `KytyHostShaders.CheckedInIncludes` and `KytyArchitectureBoundaryIntegration.Repository` pass;
  `KytyArchiveDagIntegration.Repository` is not registered in this build. `kyty_agent
  playable-regression` was not run. The sweep binary still held an inert diagnostic block (read
  only under its own environment variable) that was then removed from the tree.

## Windows strict sweep: thread exit, write leases, pipeline cache, host paths (2026-11-04)

Host: Windows 11, Intel Arc A770, driver 32.0.101.9150, MinGW UCRT build, strict runs at the
60 fps present limit. `PPSA03969 - F.I.S.T.: Forged In Shadow Torch` is the title that reached
each of the defects below in turn.

- **Guest thread exit, fixed** (`source/emulator/src/Kernel/Pthread.cpp`).
  - Observed: F.I.S.T. stopped with `0xC00000FF` (`STATUS_BAD_FUNCTION_TABLE`) when a guest
    thread called `pthread_exit`.
  - Cause: winpthreads ends a thread with an SEH unwind (`longjmp` through `RtlUnwindEx`). That
    unwind walks the guest frames on the guest stack, which have no unwind tables.
  - Fix: on Windows the thread entry records a `__builtin_setjmp` point on the native frame that
    enters the guest code, and `PthreadExit` returns there with `__builtin_longjmp`, which does
    not unwind. The entry restores the native stack record that `InvokeOnStack` did not restore
    and returns the exit value, so join sees it. Other hosts keep `pthread_exit`.
  - Verified: `EmulatorKernelLifetimes.PthreadExitEndsTheGuestThreadWithItsValue` (exit from a
    nested guest call, join returns the value) passes; with the host `pthread_exit` restored, the
    test process ends inside the test. F.I.S.T. no longer stops there.
  - Limit: the main guest thread and key destructors have no such entry frame; a `PthreadExit`
    there stops explicitly with `EXIT_NOT_IMPLEMENTED` on Windows.
- **Write leases with sub-page bounds, fixed** (`source/lib/Sys/src/SysWindowsVirtual.cpp`).
  - Observed: F.I.S.T. stopped with exit 139, a write access violation from guest code or a host
    copy on a committed private page that the host held `PAGE_READONLY`. The guest protection of
    the range was `0xf2` (CPU write allowed), the dirty-page tracker had no entry for the page and
    no write lease covered it.
  - Cause: the tracker removes write from ranges whose end lies inside a page. `VirtualProtect`
    changes the whole page, but the Windows backend recorded the lease only up to the range end.
    A later restore of an enclosing range read the rest of the page from the host, which was the
    `PAGE_READONLY` set by the removal, as guest protection and applied it to the whole page. A
    protection trace showed the sequence: removal of `[0x…53000, +0x1840)`, then a restore that
    set the gap `[0x…54840, 0x…55000)` to `PAGE_READONLY`, then the fault in `0x…54000`.
  - Fix: write removal, capture and restore round their range to whole host pages, as the Linux
    backend does through page indices.
  - Verified: `CoreVirtualMemory.RestoreAfterRemoveWriteReturnsEveryTouchedPage` fails without
    the rounding and passes with it; `CoreVirtualMemory`, `EmulatorGraphicsDirtyTracking`,
    `EmulatorGpuMemoryFault` and `EmulatorKernelLifetimes` pass (115 passed, 15 skipped). F.I.S.T.
    runs about 2 minutes and then stops on the device loss below.
  - Excluded: missing Windows demand paging (`TryDemandMap` is a stub there). `VirtualQuery` at
    the fault reported `MEM_COMMIT`, `PAGE_READONLY`, not a reserved page.
- **Pipeline cache read during pipeline creation, fixed** (`PipelineCacheStore.h`,
  `GraphicsRenderPipeline.cpp`, `DepthStencilCopy.cpp`, `GraphicsRenderFragmentTransport*.cpp`).
  - Observed: with compute recipes from earlier sessions present, F.I.S.T. stopped with a read
    of address `0x190` inside `igvk64.dll`, called from `vkGetPipelineCacheData`
    (`PipelineCacheStoreSave`, from `PipelineCache::SaveDriverCacheIfDue`), while the two
    background precompile workers created compute pipelines with the same cache.
  - The Vulkan specification allows this: `vkGetPipelineCacheData` has no host synchronization
    requirement, and `vkCreate*Pipelines` needs external synchronization of the cache only when
    it was created with `VK_PIPELINE_CACHE_CREATE_EXTERNALLY_SYNCHRONIZED_BIT`. Kyty creates it
    with no flags. The Intel Windows driver faults anyway.
  - Fix: every pipeline creation that passes the shared cache holds `PipelineCacheAccess()`
    shared, and the checkpoint save takes it exclusive with a try-lock, skipping the save while
    a compile holds it.
  - Verified: the driver fault did not occur in the six runs with the lock and the recipes
    present (six of six runs before it faulted there). Five of them stopped earlier on the other
    defects in this record; the longest ran about 2 minutes and still wrote the title's driver
    cache file (46.8 MB) during the run.
  - Excluded: the loaded pipeline blob. A run without the stored cache faulted the same way.
- **Host paths with `\` and case-insensitive names, fixed** (`FileSystemPath.h`,
  `Kernel/FileSystem.cpp`, `LibSaveData.cpp`, `PipelineCacheStore.cpp`, agent `CaptureRun.cpp`).
  Host paths handed to Kyty used `u8string()`, which uses `\` on Windows, while Kyty splits host
  filenames on `/`; they now use `generic_u8string()`. The exact-spelling lookup is skipped on
  Windows, where any spelling opens the file, and a guest name is matched through
  `FindEntryIgnoringCase` there. The capture runner names its endpoint with
  `LocalAgentEndpoint` instead of a `/tmp` socket path.
- **Open, found here:**
  - F.I.S.T. stops after about 2 minutes with `VK_ERROR_DEVICE_LOST` from `vkGetFenceStatus`
    (`GraphicsRenderCommandBuffer.cpp:2776`). Whether this is the PPSA22520 - ANIMAL WELL hang
    (a guest device address translation vertex shader) is not yet established.
  - `games-matrix` now gives every case a `KYTY_CRASH_REPORT` path, so a 139 in a sweep leaves
    its `crash-context.json`.

## Windows host memory queries, mappings and test build (2026-11-04)

Host: Windows 11, Intel Arc A770, driver 32.0.101.9150, MinGW UCRT build, strict runs at the
60 fps present limit. `PPSA21402 - Balatro` is the reference title.

- **Frame rate, fixed** (`source/lib/Sys/src/SysWindowsVirtual.cpp`).
  - Observed: Balatro rendered at about 18 fps natively against 60 fps on Linux on the same GPU;
    the title's own log printed frame times of 0.05-0.1 s.
  - Cause: every guest copy (`sys_virtual_copy_from_guest`/`copy_to_guest`, `is_range_*`) walked
    host protections with `VirtualQuery` while holding the global `g_protection_transaction_mutex`.
    `VirtualQuery` walks the resident pages of the whole run that shares the queried attributes:
    9.4 ms on a 1 GB section view and 13 ms on a 2 GB private region, against 0.3 us near the
    region end. The audio and graphics threads serialized behind that mutex.
  - Fix: a resident page's protection comes from `QueryWorkingSetEx` (about 0.4 us per call,
    64 pages per batch). For resident pages its `Win32Protection` equals the `Protect` that
    `VirtualQuery` reports. A page that is not resident (no access, guard, untouched, decommitted
    or only touched through another view) still goes through `VirtualQuery`.
  - Verified: Balatro holds 60 fps, the configured limit, for the whole 95 s strict run, with
    either sleep variant below.
- **Open, not fixed.**
  - MinGW winpthreads `std::this_thread::sleep_for` waits about 15.5 ms for any request of 1 ms or
    more, even after `timeBeginPeriod(1)` (which `SDL_Init` already calls) and the
    power-throttling timer opt-out; requests under 1 ms return at once. `Sleep(5)` takes 5.35 ms
    and a `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` timer 5.26 ms. A draft that moved Kyty's sleeps
    to the high-resolution timer did not change the frame rate before the fix above, froze once
    at frame 902 with a thread waiting on the NGS2 mutex and exited early once, so it was
    reverted. Affected waits include the present limiter (`Graphics/Window.cpp`, `sleep_until`),
    audio (`Audio.cpp`) and fibers (`Kernel/Fiber.cpp`).
  - `slot_trace_env` (`Kernel/PthreadCond.cpp:102`) parses the environment on every condition
    wait and signal. It showed in the native profile; reading the variable once would remove it.
- **Mappings, fixed** (`SysWindowsVirtual.cpp`). Windows cannot release part of a reservation or
  a view, so an unmapped sub-range of a host reservation root stays reserved:
  - `sys_virtual_alloc_fixed` over such a range failed with `ERROR_INVALID_ADDRESS` (0x1E7). It
    now commits inside the root when the range is uncommitted, the path that
    `sys_virtual_alloc_fixed_replacing_owned_reservation` already used.
  - `sys_virtual_free_range` reported every unmap as unsupported, so `munmap` of a whole direct
    mapping returned ENOENT. It now frees a mapping whose start and size match exactly; a range
    that covers part of a mapping is still refused.
  - `sys_virtual_discard_shared_backing_range` reported success without discarding, so reused
    direct memory kept its old contents. A pagefile-backed section keeps committed pages while
    it exists, so the committed pages of the range are now zeroed through a temporary view.
- **Zero-size `operator new`, fixed** (`source/lib/Core/src/MemoryAlloc.cpp`). `mem_alloc(0)`
  stopped the process on Windows only; C++ requires a unique pointer, so both hosts now allocate
  one byte. gtest death tests reach it when they read empty captured output.
- **Windows test build, fixed.** The `unit_test` target links `Vulkan::Headers`, `easy_profiler`
  links `ws2_32`, the Linux-only AJM resample oracle in `UnitTestEmulatorAudio.cpp` is guarded,
  and `c_fseek` is declared with `int64_t` as in `LibCInternal.h` (`long` is 32-bit on Windows).
  Tests that call guest exports through `->vaddr`, `resolve()` or the catalog lookups now declare
  their function pointers `KYTY_SYSV_ABI`; with the MS x64 ABI the export read its arguments
  from the wrong registers, which showed as wrong AMPR sizes, crashes in `Json2` and `LibcString`
  and a `nanosleep` hang.
- **`kyty_agent` runner on Windows, added** (`source/agent/src/runner/RunnerHostWindows.cpp`).
  `games-matrix`, `capture-run` and `playable-regression` refused to start ("not supported on
  this host"). The Windows host starts the child suspended in a job object that ends its
  processes on close, writes its output to the case log, calls the agent through the shared
  named-pipe client with a deadline, and reports a crash as its NTSTATUS exit, which the matrix
  classifies as `host_crash`. The child keeps the Windows system variables (`SystemRoot`,
  `TEMP`, `LOCALAPPDATA`, ...), matched without regard to case. Verified with one strict
  Balatro case: `interactive`, stability reached, stopped by the runner.
- **Windows unit tests still failing** (full `kyty_unit_test` before the last ABI fixes: 2427
  passed, 38 failed, 187 skipped):
  - `EmulatorKernelMemory`: `MunmapSplitsReservedVirtualRange` needs a partial release of a
    reservation or a view (`ReservingDirectMappingTailDecommitsIt` passes since the decommit fix in
    the first record of this file);
    `FixedDirectMapConsumesPrefixOfLargerReservation` and
    `FixedFlexibleMapPreservesReservationSuffix` need demand mapping, which
    `Kernel/VirtualMemory.cpp` implements only under `KYTY_HAS_SIGNAL_EXCEPTIONS`. Direction:
    placeholders (`VirtualAlloc2` with `MEM_RESERVE_PLACEHOLDER`, `MEM_PRESERVE_PLACEHOLDER`,
    `MapViewOfFile3`) for the first pair, and the demand registry plus a `MEM_COMMIT` from the
    exception handler for the second.
  - `EmulatorFileSystemPath` (case-insensitive name matching), `EmulatorFileDescriptors` (5),
    `EmulatorNetwork` (`inet_pton`, literal resolver), `EmulatorLibcFilesystem` (`stat` of a
    link), `EmulatorLibcCxxLocale` (pthread scheduling and key destructors),
    `EmulatorKernelProcess` (the entropy device opens with ENOENT), `EmulatorSaveData`,
    `EmulatorGraphicsOperationTrace` (4) and 14 death tests (`EmulatorGraphicsState`,
    `EmulatorShaderArithmetic`, `CoreInputBounds`).
  - `EmulatorTileDetile` stops with exit 65 in
    `GpuDiagnosticSubmissionLifecycleRetainsTimedOutSession`.

## Windows host code on guest stacks overflowed its native stack (2026-11-04, fixed)

- **Observed:** on Windows 11 (Intel Arc A770, driver 32.0.101.9150), the v0.0.4-beta.1 Windows
  package stopped `PPSA21402 - Balatro` about 4 s after launch with `0xC00000FD`
  (`STATUS_STACK_OVERFLOW`) in `msvcrt.dll`, before the first frame. The same binary under Wine
  ran, because Wine supplies its own `msvcrt`.
- **Cause:** a guest thread wrote 702 bytes to its stdout descriptor: `KernelWrite` ->
  `Host::File::Write` -> `msvcrt!_write` (`Kernel/HostFile.h:111`). The text-mode `_write` path
  needs a frame over 4 KiB, and its `__chkstk` probes pages from the TEB stack limit (`gs:0x10`)
  down to the new RSP. Guest code and the HLE calls it makes run on Kyty-allocated guest stacks
  (`GuestCall::InvokeOnStack`, fiber contexts) that lie below the thread's native stack, while
  the TEB still described the native stack. The probe walked down from the native limit into the
  native guard region. Any MSVC-built callee with a large frame (CRT, system DLLs, drivers) can hit
  the same probe, and Windows exception dispatch validates RSP against the same bounds.
- **Fix:** `Core::Thread::SetStackRange` records a stack range in `NT_TIB.StackBase/StackLimit`
  (no-op on other hosts). `InvokeOnStack` records the committed guest stack for the duration of
  the call and restores the native range afterwards. Fiber switches record the target fiber's
  context range and restore the thread's range on return to the thread. `FiberObject` is
  guest-visible, so the range is not stored in it. `NT_TIB` is the only record updated:
  `TEB.DeallocationStack`, and with it `GetCurrentThreadStackLimits`, still describe the native
  stack.
- **Verified:** with the fix, a Release build (MinGW UCRT) ran Balatro for the whole bounded
  95 s strict run in both runs made. A scratch test calling `msvcrt!_write` in text mode with 702 bytes,
  from `InvokeOnStack` on a stack below the native one, fails with `0xC00000FD` on the unfixed
  tree and writes the data with the fix. The new unit tests
  `EmulatorKernelGuestRuntime.HostStackRecordCoversGuestStackDuringCall` and
  `EmulatorFiber.HostStackRecordFollowsTheRunningFiber` fail without the fix and pass with it.
- **Not a reproduction on UCRT:** the locally built unfixed binary does not crash on Balatro,
  because UCRT's `_write` does not need that frame. The published package links `msvcrt.dll`.
- **Open, found here, not fixed:**
  - A guest `pthread_exit` unwound host frames from the guest stack. Fixed by the next record's
    guest thread exit entry.
  - Guest descriptors duplicated from host stdio (`HostFile.h:281`, `DuplicateFromStream`) stay
    in the CRT's text mode, so a guest `write()` of `\n` reaches the host as `\r\n`. POSIX has
    no text mode; setting the duplicate to `_O_BINARY` would match the guest contract.
  - The Windows test build and the 15-23 fps native frame rate seen here are covered by the next
    record.

## Storage objects bound over imported guest pages (2026-10-30)

- **Observed** (`PPSA21567 - Astro Bot` 01.018, Intel Arc A770, Mesa 26.2.5, strict hub route):
  publication copies from storage objects to the guest window ran 1,000-2,000 times per 3-second
  window, moving 1.3-2.2 GB for 230-300 ms of processor time, with same-queue host waits behind them.
  A CPU and a device write on one page could also clobber each other at write-back, which is a stop
  (`RejectWriteBackConflict`).
- **Change:** a writable storage object inside one physical run gets a `VkBuffer` bound to the
  imported memory of its pages, in a window rounded to 2 MiB and at most 64 MiB. Device writes are
  guest bytes and CPU stores reach the device, so such an object needs no publication copy and no
  same-queue wait; a reader on the same queue needs a barrier after each new write. Objects outside
  one physical run, and hosts without the import, keep the copy path.
- **Binding is coarser than guest addresses.** The A770 requires 64 bytes for these buffers; a census
  (gw226) found 39 % of writable objects by count and 42 % by bytes not 64-aligned (all 16-aligned).
  The buffer then starts below the object and `VulkanBuffer::guest_offset` carries the difference to
  every consumer: storage descriptors, transfer fills, vertex binds and vertex copies, and GDS copies.
  The difference must be a multiple of `minStorageBufferOffsetAlignment`; otherwise the object keeps
  the copy path.
- **Measured** (one 150 s and one 300 s strict run against gw225, heavy unrelated host load in all of
  them, so frame rates are not a comparison):
  - gw228, before unaligned objects: publication calls fell about 60 %, bytes did not.
  - gw230 and gw231: publication calls are 0 in every window.
  - Fence wait time in the matching windows: 2.62 s (gw225) to 1.73 s (gw231) in window 4.
- **Verified:** full `kyty_unit_test`, 2,695 passed; `games-matrix` strict, 26 of 28 titles interactive and
  every case with the outcome of the baseline (`PPSA07393` crashes at boot, `PPSA01341` is parked; the
  4 further `launch_failed` cases were loose `decrypted` copies, which discovery now rejects); validation run gw232 (300 s) has only the
  `VUID-vkCmdDispatch-format-07753` messages already in gw224 (12 in each).
- **Not established:**
  - Hosts other than the A770 are untested, including the host-pointer import path.
  - A reader on another queue now relies on the guest's own ordering and has no host wait. Vulkan gives
    no availability guarantee between queues without a semaphore, and no failure has been seen.
  - The queue-8 device time is unchanged: this moves processor work and waits, not the shader cost.

## Guest `fprintf` read past its buffer and `strto*` dropped range errors (2026-10-30, fixed)

- **Found by review** of `source/emulator/src/Libs/LibC.cpp`; no title is known to reach either
  path.
- `fprintf` and `vfprintf` formatted into a 64 KiB stack buffer, then wrote the full formatted
  length, so output longer than 64 KiB read past the buffer. Longer output is now formatted again
  into a heap buffer of the reported length; the formatter copies its argument list, so both
  passes read the same arguments.
- `strtod`, `strtof`, `strtol`, `strtoul`, `strtoll` and `strtoull` returned the host result but
  left the guest `errno` untouched when the host reported `ERANGE`. They now store `ERANGE` in the
  guest errno slot; other host errno values are not mapped.
- Verified by review and build only: no test or title reaches either path. The gw164 run of the
  mspace record below used the same build and kept its frontier.

## Guest mspaces fragmented and reported freed memory as in use (2026-10-30, fixed)

- **Observed** (`PPSA21567 - Astro Bot` 01.018, Intel Arc A770, strict default-route runs):
  - The title prints `JsParticle heap memory is full!` about 65 times a run, in passing and failing
    runs alike, for requests of 69 KB to 1.3 MB against a 36 MiB `sceLibcMspace` heap. The title
    prints it after the particle heap fails a request and then retries the request on its engine
    allocator, so each message marks a spill, not a lost allocation.
  - A temporary arena walk at each failed request (gw154) found 16.9 MB free in 467 chunks, the
    largest 199392 bytes, beside 20.8 MB in use in 8592 chunks. The guest asked for 207915 bytes.
  - `sceLibcMspaceMallocStats` reported 34 MB in use for the same arena.
- **Cause.** `MSpace.cpp` kept freed chunks in exact-size lists and carved every other request
  from one "key" chunk, merging free neighbours only after that chunk ran out. Freed chunks were
  reused only by a request of exactly their size, so free space splintered between live blocks.
  The in-use statistic was the arena minus the key chunk, so every listed free chunk counted as
  used.
- **Fix.** A freed chunk merges with both free neighbours at once. Malloc takes the best fit:
  exact lists for chunks of 2-10 blocks, then 116 segregated bins (four per power of two) with a
  bitmap to find the next non-empty bin. In-use statistics count checked-out blocks. The block
  format, alignment prefix, out-of-memory callback loop and nested-heap checks are unchanged.
- **Verified.**
  - New `CoreMSpace` tests: `MixedWorkloadKeepsLargeRequestsSatisfiable` and
    `StatsTrackInUseBytes` fail before the fix and pass after it;
    `RandomizedStressKeepsDataIntact` (20000 operations, aligned and plain blocks, realloc) passes
    on both. The 9 `CoreMSpace` tests pass; `ctest --no-tests=error -R '^KytyUnitTest$'` runs the
    whole unit binary (2704 cases) and passes, exit 0.
  - gw155 (strict default route, 330 s, with the temporary arena probe): the particle heap message
    appeared 0 times and no mspace request failed. The run reached the hub and stopped at the
    hub-start command buffer assert of `docs/titles/robot-platformer.md`, so that assert does not
    depend on the particle heap.
  - `kyty_agent games-matrix --mode strict` (32 cases, 60 fps limit): 26 interactive, 4
    launch_failed, 1 host_crash and 1 stalled at its first frames, the same frontier per case as
    the three matrices of 2026-10-29.
- **Fixed later the same day** (`source/lib/Core/src/MSpace.cpp`,
  `source/emulator/src/Libs/LibCInternal.cpp`), defects found by reading the allocator, none seen
  in this title:
  - `MSpaceInternalRealloc_align` kept the raw chunk when the new size fit within 128 bytes of
    the old one, then recomputed the aligned pointer for the new boundary without moving the data,
    so a block from `memalign(4096, n)` resized through the 32-byte path came back pointing away
    from its data. The block now stays in place only when its pointer is still aligned for the new
    boundary and its chunk holds the new size within the same 128-byte slack; otherwise the data
    moves to a new aligned block, bounded by the old usable size.
  - `MSpaceInternalMallocUnsafe` rounded with `(size + 11) / 8` in 32 bits, which wrapped to a
    zero-block request within 11 bytes of 4 GiB, and its out-of-memory loop bound
    `ctx.capacity * 16` wrapped for arenas of 2 GiB or more. Both are computed in 64 bits, and a
    request larger than the arena is refused before the free lists are searched.
  - `LibcMspaceFree` dropped the result of `Core::MSpaceFree`; a refused free (unknown mspace, bad
    header, pinned block or a block backing a nested arena) is now logged, rate limited.
  - Verified: the new `CoreMSpace` tests `ReallocOfOverAlignedBlockKeepsData` and
    `OversizedRequestIsRefusedWithoutTouchingArena` fail before the fix (the realloc test reads
    other bytes after both resizes; the oversized request crashes the test binary) and pass after
    it, with the 11 `CoreMSpace` tests. `ctest --no-tests=error` over the build: 105 of 108 pass,
    1 skipped, and the 2 failures are the open EVENT_WRITE 0x38 record below. gw164 (strict
    default route, 330 s, 60 fps limit, `PPSA21567 - Astro Bot` 01.018, Intel Arc A770) took the
    same boot, title, world map and intro path, logged no refused free, and stopped at about
    228 s at the hub-start command buffer assert of `docs/titles/robot-platformer.md`.

## GDS is shared across queue families (2026-10-24)

- **Observed.** After compute queues moved to a compute-only family, a title
  that initializes GDS on a compute queue and later binds it on the graphics
  queue stopped at boot with `GDS queue-family migration is unsupported`.
- **Cause and fix.** The GDS buffer is created through the common buffer path,
  which already applies concurrent sharing across every used family; the
  first-use family check still treated it as exclusively owned. The check and
  the owner field are removed.
- **Verified.** A strict boot on Intel A770 passes the publisher card, the
  studio logo and the title, and loads the intro level.

# Cross-title records (2026-10-10 onward)

Records moved verbatim from `docs/BRINGUP.md`, newest first. The bring-up
manual keeps the invariants, methodology, frontier and an index of every
record. Titles are named by PS5 content ID and public name (`AGENTS.md`).

## Small `DMA_DATA` stores behind a consolidated wait retire it first (2026-10-27, fixed)

- **Observed** (`PPSA03061 - void tRrLM();++ //Void Terrarium++`, Intel Arc
  A770, Mesa 26.2.5, strict runs without the present limit): the title menu
  froze with the last frame on screen. 2 of 4 runs froze, one after about
  2 s; `kyty_agent status` showed presents stopped and the submitter parked
  in the decode-completion hold of 32b27516.
- **Cause.** Each frame the guest submits a small command buffer that clears
  a scratch dword inside the command buffer itself, releases 1 to it at end
  of pipe, waits on it with `WAIT_REG_MEM`, and then copies an 8-byte token
  with `DMA_DATA` to its "command buffer consumed" marker. The wait's
  producer is a plain label store of the same queue, so the command
  processor consolidates it and goes on; the label store becomes visible at
  fence completion. `DMA_DATA` was executed at parse time, so the marker
  was visible before the label. The guest then reused the ring memory for
  its next large command buffer, and the late label store wrote 1 over the
  address dword of that buffer's `RELEASE_MEM` (the scratch dword and that
  dword share an address). The release went to `0x2000000001`, the
  following `WAIT_REG_MEM` never resolved, and the submitter stayed held.
- **Evidence.** A conditional hardware watchpoint (`== 1`) on the address
  dword of the three large command-buffer slots caught
  `LabelManager::FireCallbacks` (from `CompleteSubmission`) writing it; a
  breakpoint on `LabelManager::Create32` for that address showed the label
  created by `cp_op_release_mem` of the small buffer. The watchpoint was
  checked on the legitimate value first. This is the `DMA_DATA` form of the
  `WRITE_DATA` ordering fixed for `PPSA03706 - My Friend Peppa Pig`
  (`docs/titles/preschool-unity.md`, 2026-10-25).
- **Excluded.** The decode-completion hold (32b27516) is not the root: it
  only keeps the submitter parked once the corrupted wait cannot resolve.
- **First fix, withdrawn** (52d28b6f): one- and two-dword `DMA_DATA` stores
  behind a consolidated wait or a pending deferred store were published at
  end of pipe like `WRITE_DATA`. It fixed the menu, but it regressed
  `PPSA21567 - Astro Bot`: its frames open with a consolidated drain wait,
  so every small store later in the batch reached memory only at fence
  completion, after the GPU work of the same batch that reads it. At the
  first crash-site hub frame the GPU job timed out (`xe` "Timedout job" on
  the render ring, then `vkWaitForFences` -4) in 3 of 5 route runs; 0 of 9
  runs of the binaries before it hung there.
- **Cause of the regression.** End-of-pipe publication is later than the
  CP order: the CP passes the wait once the label lands and then stores at
  once, before it reaches the following work. Deferring the store to the
  fence moves it behind that work.
- **Fix** (`CommandProcessor::RetireBeforeStore` in `GraphicsRun.cpp`,
  called from `cp_op_dma_data` and `cp_op_custom_dma_data`): a `DMA_DATA`
  store that follows a consolidated wait first waits for that wait's
  producer submission, and a one- or two-dword store over bytes that an
  end-of-pipe store still targets waits for that producer; then it stores
  at parse time. It submits the work recorded so far only when the producer
  is still in the command buffer being recorded. The store lands after the
  label, as on the CP, and before any later work of the batch reads it.
  `WRITE_DATA` keeps its end-of-pipe deferral (2b17707f,
  `docs/titles/preschool-unity.md`).
- **Cost.** A first version submitted on every such store: it tripled the
  buffer flushes and slowed the robot platformer's intro by 25-30 %. The
  fix submits only for a producer that is still being recorded.
- **Verified.** Void menu, five strict 80 s runs without the present limit:
  no stall, about 52,000 presents each. Repository gates and the packet,
  `DMA_DATA`, `WRITE_DATA`, wait and command-processor unit suites
  (355 tests) pass. A strict 480 s robot platformer run on Intel A770
  reached the crash-site hub and stayed there with no GPU timeout, together
  with the native hub OR reductions (`docs/titles/robot-platformer.md`,
  "hub OR reductions run natively"), which removed a second cause of a hub
  GPU timeout; the two causes were not separated by a run.
- The first fix's strict `games-matrix` sweep at the 60 fps present limit,
  together with the survival-title depth-only fix
  (`docs/titles/survival.md`, 2026-10-27), had 26 of 32 cases interactive
  against 23 of 32. The sweep has not been repeated with this fix.

## Semaphore waiters woke each other without end (2026-10-29, fixed)

- **Observed** (`PPSA21567 - Astro Bot`, Intel Arc A770, strict warm 400 s dune runs, per-thread
  `/proc` counters read every 30 s):
  - Eight guest threads were each on CPU about 40% of the time, about 26% of it in the kernel.
    Each switched context about 116000 times a second. Together they used about 3.2 of the
    host's 12 CPUs.
  - A user-time profile (gw125) placed all eight in `KernelWaitSema`, in futex wake and wait.
- **Cause.** `KernelSemaPrivate::Wait` broadcast the condition variable each time a waiter woke,
  and again whenever a wait call returned. Only `Cancel` (waiting for the waiter list to empty) and
  `Delete` (waiting for active calls to end) need those notifications. With two or more waiters
  on an empty semaphore, one `Signal` started a loop: each woken waiter found no count, rewoke the
  others and waited again.
- **Fix.** The waiter notifies only when a cancel is waiting and the waiter list is now empty, or
  when a delete is waiting and the last active call ends. This is the rule `EventFlag.cpp` already
  follows.
- **Verified.**
  - The new `SemaphoreSignalTakenByOneWaiterDoesNotCreateWakeStorm` test (8 waiters, one
    `Signal`) used 787 ms of process CPU in a 250 ms sample before the fix and passes after it.
  - 141 kernel, semaphore and pthread tests pass; one is skipped, as it was before.
  - gw127 against gw126, same route, store and settings: process CPU fell from about 420% to 96%
    and the eight threads dropped out of the busiest list.
  - Frame rate and command-processor cost are unchanged within noise: about 9.7 fps over windows
    9-13 in both, and 195 against 186 us/draw. Captures match.
  - The command-processor thread was not starved before the fix (its run-queue time was below 1%).
    The fix frees host CPU, not frame time, on this 12-CPU host.
  - Strict `games-matrix` sweep at the 60 fps present limit: every case has the same outcome as
    the previous sweep (`f0db2e1b5`, 26 of 32 interactive), and no interactive case lost
    presents beyond run-to-run spread.
  - A waiter takes on count alone, and `Signal` still wakes every waiter, so no waiter can be
    left asleep with count available.

## Open: PPSA01341 - Demon's Souls stalls at boot (2026-10-29, parked)

- **Observed.**
  - Intel A770, kernel `7.2.11-zen1`, `8f3b5d6b6`. Strict runs des1 and des2 (300 s and 260 s)
    stop at frame 3 with 2 presents, and the command processor gets no draw or dispatch after
    about 60 s.
  - The games matrix shows it as `controlled_timeout` at 2 presents: its 120 s deadline ends the
    case with SIGTERM. The label flips between sweeps at the same 2 presents: `presenting` on
    `51dc2553e`, `controlled_timeout` on `f0db2e1b5`.
  - On 2026-10-26 at `b248d1a57` the same title reached a gray loading screen at 0.2-0.9 fps.
- **Localized.**
  - `kyty_agent threads` at 175 s: the main guest thread waits on event flag 3, and 11 job-worker
    threads (entry `0x900841a80`) are in no tracked wait.
  - Those 11 threads and one more host thread run at about 100% CPU each on a 12-CPU host.
  - A static read of `EventFlag.cpp` shows that polls return `EBUSY` without blocking, so a guest
    poll loop on an unset flag or label spins this way.
  - The word the workers poll and its producer are not identified. Two attempts to sample their
    stacks as perf's parent lost the data when the harness killed perf (`EXIT=137`).
- **Boot cost, fixed (2026-11-02).**
  - The guest resolves its whole package (223,261 files, 19,698 directories) in batched path
    resolves; temporary counters showed more than 90,000 resolves at about 1,000 per second, no
    misses, about 30 host system calls per path. `05f79da2f` resolves a package file with one
    lookup, with the host directory cached. "Starting main loop" moved from 52-66 s to 17-18 s.
    Not rerun on other titles beyond the suite and the matrix.
- **Stall after the main loop, localized (2026-11-02).**
  - It is not a poll on the GPU. The 12 workers are the guest's normal idle spin in its job
    scheduler and the main thread waits for its frame event. A debugger dump of the scheduler's
    job queues shows a chain: the game loop job and the render thread job wait on a counter
    that the render job completes, and the render job waits on an early counter that stays at 1.
    The owner of that counter is not identified, and a hardware watch on it reported no write at
    all, not even initialization, so that watch is not trusted.
  - The title's own "job system deadlocked" message is not logged.
- **Unverified lead, not implemented.** `DRAW_INDEX_INDIRECT` drops the base vertex and start
  instance register fields of the packet (`GraphicsRunOpParsers.cpp`). It cannot be verified on
  this title until it boots.
- **Parked** at the maintainer's request (2026-10-29) in favour of `PPSA21567 - Astro Bot`
  performance.
- **Next step.**
  - Attaching perf with `-p` is refused at `perf_event_paranoid` 2, so perf has to start the
    process and be stopped with SIGINT before the run is killed.
  - Then compare one run of the 2026-10-26 binary to confirm the regression range.

## Open: index objects over pending storage (2026-10-27, found by inspection)

- **State.** The index bind has the shape the vertex bind had before the
  beat 'em up black-frame fix (`docs/titles/beat-em-up.md`, 2026-10-27):
  writable storage in use refuses the transient index snapshot, and the
  fallback `IndexBufferGpuObject` is seeded from guest bytes
  (`GraphicsRenderDraw.cpp`, the `GpuMemoryCreateObject(..., IndexBufferGpuObject())`
  calls in `GraphicsRenderDrawIndex`, its fragment-transport branch and
  `GraphicsRenderDepthStencilCopy`). An index range written by a dispatch
  that has not been written back would be drawn with stale indices, and the
  vertex range resolved from them on the CPU (`ResolveIndexedVertexRecords`)
  would be stale as well.
- **Not observed.** No title is known to draw GPU-written indices through
  this path; no fix was made without a reproducer.
- **Direction.** Because the CPU reads the indices to size the vertex range,
  a device copy is not enough: draw preparation would write back the
  completed results over the index range and make any pending one a
  dependency, as `GpuMemoryWriteBackStorageForGuestSeed` does for results of
  another queue.

## Open: `KYTY_DUMP_VIDEOOUT` stops on a display image without a guest address (2026-10-27)

- **Observed** (beat 'em up intro, strict run with `KYTY_DUMP_VIDEOOUT=1`):
  the run stops in `UtilImageToBuffer` (`Utils.cpp:347`,
  `RequireGuestAddressableImage`, "image-to-buffer readback") when the dump
  reads back a present source. Diagnostics only; normal runs are unaffected.
- **Direction.** Read the present source back through the host image the
  presenter uses instead of the guest-addressable readback.

## A declared unsigned sampled bank is left unwritten (2026-10-26)

- **Observed.** A validation run of robot platformer (PPSA21567) at
  `hub_crashsite_tutorial` reports a draw whose descriptor set was never
  updated at set 0, binding 7, index 0. The layout assigns, for a pixel stage
  that also binds storage buffers, storage 0, sampled 1, storage images 2,
  array 3, 3D 4, sampled uint 5, array uint 6, 3D uint 7 and depth 8, so the
  report matches the 3D unsigned bank; the full validation message (which
  names the descriptor type) is not yet captured, so that identity is a
  match, not a conclusion.
- **Cause.** `ShaderBuildDescriptorLayoutPlan` declares all three unsigned
  sampled banks whenever the bind holds any unsigned sampled texture, and
  sizes each declared bank with the shape's total descriptor count
  (`ShaderDescriptorLayoutPlan.cpp:64-75`). `DescriptorCache::BindDescriptors`
  only writes a shape's unsigned bank when that same shape has an unsigned
  texture (`GraphicsRenderDescriptor.cpp:695-720`), so a bank the layout
  retains for the module's unsigned load path is left unwritten when the
  unsigned resources live in another shape. The generated module keeps the
  numeric selection for mixed binds (`ShaderSpirvImage.cpp:4098`, `4438`) and
  declares the unsigned banks sized by the shape totals
  (`ShaderSpirvGenerator.cpp:1284-1318`, `1863-1896`), so the binding is
  statically used even when no descriptor of that shape carries the unsigned
  tag. The draw-time bank is chosen from the texture descriptor's own format
  (`GraphicsRenderBind.cpp:4485-4516`), so a resource table rewritten after
  pipeline creation can also select a bank whose static count left it empty.
  The mirror case exists: when every texture of one shape is unsigned in a
  mixed bind, the writer sets that shape's signed count to zero while the
  plan still declares the signed bank with the shape total
  (`GraphicsRenderDescriptor.cpp:700-706`).
- **Open.** Whether the unwritten descriptor contributes to the queue-8
  device lost is not established: the hub draw executes and the loss surfaces
  later at a fence wait. Next: capture the complete validation message with
  `KYTY_SHADER_VALIDATION=1` at the hub, then write every declared unsigned
  bank with valid unsigned views for its shape (a 1x1 R32_UINT 2D, array and
  3D placeholder held by the descriptor cache, bound when the shape has no
  unsigned texture), or mark the empty declaration partially bound, and
  measure both options on the same scripted route.

## A suspended batch waits for the command processor (2026-10-26)

- **Observed.** On Intel Arc A770 (Mesa ANV 26.2.5) the merged runtime stopped
  presenting at boot (`frame 1`, `present 0`) while a guest thread held a
  mutex whose owner polled its end-of-pipe event queue, and every command
  processor was parked in `WaitForSuspendedRuns`. The `KYTY_WAIT_TIMEOUT_MS`
  deadline named 8-byte `WAIT_REG_MEM` waits (function equal, reference 1) on
  CPU-written labels with no pending GPU producer; `KYTY_WAIT_TRACE` recorded
  77 suspensions and no end-of-pipe label for one of them.
- **Cause.** `GraphicsRing::SetDecodeReleased` signaled the decode completion
  of the batch suspended at the wait as well as the queued batches. The
  suspended batch's completion interrupt follows the packets after the wait,
  so the command processor cannot have consumed them yet; returning its
  submitter let the title take a lock ahead of the thread that stores the
  awaited value, and the wait never resolved.
- **Change.** While decode waits on a value no submitted GPU work writes, only
  queued batches' submitters return. The suspended batch keeps waiting until
  decode continues, matching the command processor's in-order consumption.
- **Verified.** Robot platformer (PPSA21567), strict 420 s run: 3832 presents
  in 360 s with no stall; the HLE-only merge control presents 3374 in 420 s.
  Reverting the whole release instead gives 586 presents at 45 s, one ~90 s
  stall that recovers, and 2157 presents at 360 s.

## GDS backing shared across queue families (2026-10-26)

- **Observed** (robot platformer, Intel Arc A770, Mesa ANV 26.2.5, strict,
  1280x720, `fc_script` with the first-gameplay route): once the Gen5
  AGC/AgcDriver HLE implementations let the title issue its GDS work, startup
  stopped immediately at `GDS queue-family migration is unsupported: owner=1
  requested=0` (`GdsBuffer::Init`). The first command buffer touched GDS on a
  compute family and the next one on the graphics family.
- **Cause:** the guard predates concurrent resource sharing. With more than one
  queue family the context creates every image and buffer with
  `VK_SHARING_MODE_CONCURRENT` (`VulkanApplyResourceSharing`), so one GDS
  backing needs no ownership transfer. The guard could only fire in a context
  that already shares resources concurrently; otherwise every queue reports the
  same family.
- **Change:** `GdsBuffer::Init` no longer tracks an owner family; the sharing
  mode and the recorded barriers are unchanged. This does not qualify exclusive
  ownership migration: cross-family ordering still relies on the guest's waits
  and labels, as for every other concurrent buffer.
- **Verified:** the red run exited at initialization (status 65). After the
  change a bounded strict run reaches `StartLevel title` at 0:44 and loads the
  worldmap (3.4 s) with no fatal stop in its 180 s window; a 300 s warm-cache
  run then runs `intro_next` and starts the crash-site tutorial load;
  `kyty_gds_transfer_integration` passes and the full unit suite reports 2519
  tests, 2505 passed, 0 failed.

## Render-target scaling on the AMD integrated GPU (2026-10-25)

- **Question:** the AMD Radeon 610M (RADV, 2 compute units) ran the slowest
  titles at 9-19 fps in strict runs, which force `Native`. The preschool
  Unity title's command processor spent 43 ms per frame in fence waits,
  almost all from `RetryGuestDeviceAddressDraw` waiting for a 192 KiB
  HTILE-linked storage buffer that overlaps a device-address range
  (`StorageIsWholeGuestContent` refuses depth metadata, so it is not
  published on the device).
- **Not the bound:** a removed diagnostic that published those buffers
  anyway removed the waits but left the title at 17.1 fps against 18.0. The
  wait only moved the command processor's idle time; the GPU is the bound.
  The exclusion stays.
- **Measured** at `Fixed` 1280x720 with `RenderResolutionScope =
  RenderTargets`, one user-recorded route per title, against the strict
  `Native` runs:
  - preschool Unity title, outdoor gameplay: 20.6 fps against 17.8;
  - dungeon crawler gameplay: 30.9 fps against 14.5;
  - well platformer gameplay: 24.3 fps against 19;
  - fishing title: 11.2 fps against 11, CPU-bound (see its title record);
  - first-person puzzle, first room: 11-12 fps against 9, and 12-13 fps at
    640x360, so its bound is GPU work that the display extent does not
    scale.
- Captures stay correct and no run stopped. The scope stays opt-in; the
  launcher's Quality, Balanced and Performance presets select it.

## Vertex objects cover the declared stream (2026-10-24)

- **Observed** (beat 'em up gameplay, Intel A770, strict runs at the 60 fps
  present limit, replaying a user-recorded route that reaches combat at
  about 79 s): vertex bindings over GPU-written storage cannot use a
  transient snapshot and create a GPU vertex object instead. Temporary
  counters (removed) over 100,000 such binds: two vertex V#s, each a
  288 KiB pool, gave about 5,700 distinct windows each, because every draw
  shifts the stream base by its vertex offset and ends it at its own last
  record. Each window was a new object that reclaimed the crossing peer:
  25,582 objects for 100,000 binds.
- **Fix** (`BindVertexBuffers`, `GraphicsRenderBind.cpp`): when the declared
  stream (stride times records) is at most the read-only transient limit
  (4 MiB), the vertex object covers the whole declared stream from the V#
  base, and the draw's shifted start becomes the bind offset. Every draw of
  the pool then takes the exact-match reuse path. Fetches stay inside the
  records the V# declares. Larger streams keep the per-draw window.
- **Result:** 239 vertex objects for 100,000 binds. Over the same replayed
  route, the gameplay window between the 60 s and 120 s status reports
  presented 1,824 frames against 1,674 (+9%), and the run ended at 35.3 fps
  against 31.8. Captures match frame for frame in content.
- **Verified:** all 113 tests pass.

## In-memory database name ends with an empty parameter list (2026-10-24)

- **Observed** (Linux, executables linked with LLD): `GpuMemory::DbgInit`
  stopped at `GpuMemoryDbg.cpp:42` because `Connection::CreateInMemory`
  failed. `sqlite3_open_v2(":memory:")` returned `SQLITE_ERROR` with
  "unknown cipher 'textkey'". `sqlite3PagerFilename` returned a `""` literal
  for an in-memory database, and `CodecConfigureFromUri` passed it to
  `sqlite3_uri_parameter`, which reads the URI parameters after the name.
  The bytes after the literal belong to whatever string the linker placed
  next: with bfd it was a zero, with LLD's merged literals it was a
  `cipher`/`textkey` pair. 14 of 113 tests failed this way.
- **Fix** (`3rdparty/sqlite/src/sqlite3.c`): the in-memory name is a
  zero-filled static array, so the parameter list after it is empty
  whatever the linker does with literals.
- **Verified:** with LLD all 113 tests pass, including the graphics
  diagnostics integration.
- **Open (build):** the executables rely on bfd exporting every symbol that
  a linked shared library also defines (4471 dynamic symbols in
  `fc_script`). Kyty replaces `operator new`/`delete`
  (`lib/Core/src/MemoryAlloc.cpp:784`) and links libstdc++ statically; LLD
  exports 19 symbols by default, so a block allocated on one side was freed
  on the other and 62 unit tests stopped at the `mem_block_magic` check
  (`MemoryAlloc.cpp:91`). Passing a `--dynamic-list` of the dependencies'
  defined symbols restores the same export set and every test passes.
  Direction: make the export explicit in the build (for example a
  generated dynamic list) before LLD becomes a supported linker.

## Range-cache span index links slots in place (2026-10-24)

- **Observed** (anime fighter, Intel A770, strict run at the 60 fps present
  limit): with the ordered-set span index of the record below, the two range
  caches held 4.1% of the CP thread inclusive, and the set's tree insert and
  rebalance 5.5% as a leaf, because every store and invalidation allocated or
  moved a tree node.
- **Fix** (`GpuMemoryRangeQueryCache.h`): each length class hashes span
  starts into 1,024 buckets as wide as the class bound, and slots are linked
  into their bucket in place (one link per slot, no allocation). A range
  visits the buckets that can hold an overlapping start, at most 1,024 per
  class, plus the single list of spans longer than 256 MiB; the caller still
  checks every candidate span as before.
- **Result:** in the fighter the range caches fell to 1.3% inclusive and the
  tree leaf to 1.5% (what remains belongs to other users of `std::set`).
- **Verified:** unit tests pass (2465, including the two span-index cases of
  the record below), all 113 tests pass. Sweep with no stop: racing 60 fps,
  anime fighter 53.1 fps in the tutorial (45.7-48.9 before), isometric
  roguelike 60 fps, insect platformer sequel 60 fps, fishing dock 21.6 fps
  (inside its 19.1-23.6 band), beat 'em up intro cutscene 25.8 fps
  (video-paced, 23-29).

## Storage page generations are read only for an upload (2026-10-24)

- **Observed** (beat 'em up, Intel A770, strict runs at the 60 fps present
  limit): `GpuDirtyPageTracker::PageGenerations` held 4.3% of the CP thread
  in gameplay and 23.9% in a window of the intro cutscene, always under
  `GpuMemory::Update` from `CreateObject`. `Update` read one generation per
  4 KiB page of every tracked storage buffer it checked, before knowing
  whether the buffer changed; a clean buffer returned without using them.
  The upload itself (`update_func`) took 0.5% of the gameplay profile.
- **Fix** (`GpuMemoryCreate.cpp`): the generations are read after the
  unchanged-buffer return, still after `BeginRead` armed the pages and before
  the upload, so the changed-page runs and the stored generations are the
  same as before.
- **Result:** `PageGenerations` no longer appears in the cutscene profile. In
  that cutscene the CP thread is mostly idle and the frame rate (23-29 fps)
  did not move; no gameplay window was reached in the measured runs.
- **Verified:** unit tests pass (2465), graphics diagnostics integration
  passes (15). Sweep with no stop: racing 60 fps, anime fighter 45.7 fps in
  the tutorial (45.7-48.9 in earlier runs), fishing dock 20.3-20.4 fps (19.1-23.6
  across today's runs on earlier builds).

## Range-query caches invalidate only overlapping spans (2026-10-24)

- **Observed** (beat 'em up gameplay, Intel A770, strict run at the 60 fps
  present limit): after the record below, `BindVertexBuffers` held 28% of the
  CP thread and its vertex-buffer `CreateObject` 19.5%, with `Free` 7.4% and
  `CreateBlock` 4.3%. Temporary counters (removed) showed about 90% of vertex
  bindings refusing the transient snapshot because the range overlaps a
  writable storage buffer (compute writes the vertex data), so the binding
  creates and reclaims objects every draw. Each block create or delete
  invalidated the overlap-snapshot cache (4,096 slots) and the per-heap
  adaptive cache (up to 4,096) by scanning every slot: about 3.94 us per call
  for the two together, plus 1.02 us in the materialization cache.
- **Fix** (`GpuMemoryRangeQueryCache.h`): `GpuMemoryRangeSpanIndex` keeps the
  slots of both range caches in ordered sets by span start, one set per span
  length class (4 KiB, 64 KiB, 1 MiB, 16 MiB, 256 MiB, longer). A class of
  spans at most `bound` bytes long can only overlap a range from a start
  within `bound` bytes below it, so invalidation visits only those slots.
  Store, invalidation and `Reserve` keep the index in step with the slots.
- **Result:** the two range caches fell from 3.94 to 0.18 us per block call
  in the intro cutscene; in gameplay (three times the block churn) all three
  caches together cost about 1.35 us per call, against about 5 us before.
- **Excluded:** the same index in `GpuMemoryMaterializationCache`, replacing
  its clean-range replay of the store log. Recording invalidates the same
  attachment ranges every draw, and the writer's own entries survive those
  invalidations, so every call walked all of them: in the racing title the
  index walk took about 42% of the CP thread and the run fell from 60 to
  12 fps (anime fighter 49 -> 32, isometric roguelike 60 -> 48). The
  materialization cache keeps its clean-range replay.
- **Verified:** unit tests pass (2465, with two new range-cache cases: a long
  query invalidated from its last byte in every length class, and a replaced
  query invalidated only by its own range), graphics diagnostics integration
  passes (15). Regression sweep with no stop: racing 60 fps, anime fighter
  46.7 fps in the tutorial (more frames than the previous sweep), isometric
  roguelike 60 fps; the insect platformer sequel held 60 fps.
- **Open:** vertex bindings over GPU-written storage still create and reclaim
  objects every draw (`multi_vertex_mixed` peer reclaim); that churn, not the
  invalidation, is the remaining cost.

## Dirty-page tracker admits 4 GiB of live ranges (2026-10-24)

- **Observed** (beat 'em up intro cutscene and gameplay, Intel A770, strict
  runs at the 60 fps present limit): after the record below, XXH3 still held
  13.6% of the CP thread in the cutscene and 20.7% in gameplay, under
  `PrepareStorageBuffers` -> `GpuMemory::CreateObject` -> `Update`. Temporary
  counters (removed) showed about 500 storage-buffer hashes per 2 s window
  over ranges of 2.5-32 MiB (about 11 MiB on average), 5-6.6 GB hashed per
  window, every one unchanged and none of them registered with the dirty-page
  tracker. `RegisterRange` refused them in `AdmitPages`: all 524,288 page
  identities were live (no unreferenced, retired or revoked identity to
  reuse) across about 11,600-13,400 ranges. The title keeps more than 2 GiB
  of tracked ranges live, and a refused range is hashed whole on every use.
- **Fix** (`GpuDirtyPageTracker.h`): the page table grows from 1,048,576 to
  2,097,152 slots, so the admission budget is 1,048,576 pages (4 GiB on a
  4 KiB host). The table costs 56 MiB more host memory; full-table scans
  (large write spans, revoked-identity release) visit twice the slots.
- **Result:** with the larger table the same cutscene showed no refusal and
  storage hashing fell from 5-6.6 GB to almost nothing per window. In the
  gameplay profile XXH3 fell below 0.6% of the CP thread (from 20.7%), and
  `GpuDirtyPageTracker::PageGenerations` (4.3%) took the place of the hash;
  the camp area of gameplay held 35.8-36.7 fps (27-31 fps in gameplay before;
  one run, a foreign build overlapped its start). The intro cutscene read
  23.6-23.8 fps (21-24 before).
- **Verified:** unit tests pass (2463; the lookup tests that mirror the table
  size were updated), graphics diagnostics integration passes (15).
  Regression sweep with no stop: racing 60 fps (56.8 at the lowest sample),
  anime fighter 48.9 fps in the tutorial (about 48 before), isometric
  roguelike 60 fps, insect platformer sequel 60 fps (ends on the black load
  after the prologue, as the previous run did).
- **Open:** a title that keeps more than 4 GiB of tracked ranges live is
  refused again; the refusal is not reported outside temporary counters.

## Physical device-address scans visit only partly imported ranges (2026-10-24)

- **Observed** (beat 'em up intro cutscene, Intel A770, strict runs at the
  60 fps present limit): after the two records below, `std::_Rb_tree_increment`
  still held about 21% of the CP thread under `GuestDeviceAddressPrepareForRead`.
  Temporary counters (removed) over a window of heavy churn showed 419 full
  physical scans visiting 4.02 million ranges, 99.6% of them already fully
  imported (328 ms of walking); in steady cutscene windows about 700 scans per
  window, each started by a change of the physical-backing population. A list
  of ranges not scanned since the last population was tried first and did not
  help, because the population changes on almost every registration.
- **Fix** (`GuestDeviceAddress.cpp`): the registry keeps the set of physical
  ranges with pages not imported yet. A registration, a release survivor or a
  chunk drop that clears imported pages adds the range; a release removes it;
  `ImportPhysicalRanges` walks only that set and removes the ranges it leaves
  fully imported. A non-physical range in the set stops the emulator.
- **Result:** in the same cutscene window `_Rb_tree_increment` went from
  20.9% to 1.8% of the CP thread and XXH3 hashing from 34% to 13.6% of the
  profile. The import itself (about 135 µs per imported span) is unchanged.
- **Verified:** unit tests pass (2463). Regression sweep with no stop: racing
  57.8 fps, anime fighter controls menu about 48 fps between captures (48.2
  before), isometric roguelike 58 fps, insect platformer sequel 60 fps,
  beat 'em up 27-28 fps in combat (one sample each; gameplay read 31 in an
  earlier run at another moment).
- **Open:** each imported span still costs about 135 µs; the sorted table
  insert, the window import and the populated-page query have not been
  measured apart. (2026-11-10: in the sandbox title the populated-page query
  was 94% of import time, see "Populated-page query walked the backing past
  its range".)

## Object range queries indexed by block size (2026-10-24)

- **Observed** (beat 'em up gameplay, Intel A770, strict runs at the 60 fps
  present limit, 18-23 fps): 37% of the CP thread was `GpuMemory::FindBlocks`
  under the vertex-snapshot admission check
  (`TransientReadOnlyOverlapsAllowedLocked`). Temporary counters (removed)
  showed, per window of about 2 s, about 11,400 admission queries missing the
  overlap cache; each miss took every object of the 1 MiB index buckets the
  range touched as a candidate, on average about 5,700, to find about 11
  overlapping blocks (about 400 ms per window). The heap held about 8,400
  objects, most of them small.
- **Fix** (`GpuMemoryInternal.h`, `GpuMap2`): blocks are indexed in six size
  classes (up to 256 B, 4 KiB, 64 KiB, 1 MiB, 16 MiB and larger), each an
  ordered set by start address with the sizes of its live blocks. A query
  visits, per class, only the blocks starting between the range end and the
  range start minus the class's largest live block, and keeps those that
  reach the range. `FindBlocks` still classifies each candidate exactly.
- **Result:** candidates per miss went from about 5,700 to about 14 (the
  overlapping blocks themselves) and the miss time from about 400 ms to about
  48 ms per window; other `FindBlocks` callers went from about 31 ms to 9 ms.
  The agent's gameplay fps read 31 against 19-23 before (one sample each, in
  different runs). In the regression sweep the anime fighter's controls menu
  ran at 52.5 fps between the same captures where the previous sweep read
  48.2.
- **Verified:** unit tests pass (2463) and the graphics diagnostics
  integration suite passes (15), whose index case now expects exact
  candidates and covers a large block reaching a range from far before it.
  Regression sweep with no stop: racing 59 fps, anime fighter 52.5 fps,
  isometric roguelike 58 fps, insect platformer sequel 60 fps, beat 'em up
  32 fps in a dark intro scene.

## Device-address registry changes without whole-registry walks (2026-10-24)

- **Observed** (beat 'em up, Intel A770, strict runs at the 60 fps present
  limit): on the title screen after the intro, `std::_Rb_tree_increment` held
  28% of the CP thread, reached from `GuestDeviceAddressPrepareForRead` and
  `GuestDeviceAddressPendingWriteBack`. Temporary counters (removed) over
  each 3,000 preparations showed about 11,300 registered ranges, about 1,000
  registrations and 1,000 releases, about 360 rebuilds of the merged range
  snapshot (about 1.0 ms each), about 360 device-table rebuilds (about
  0.9 ms each, of which the Vulkan allocation was about 40 µs) and about 700
  physical import passes (about 1.4 ms each). Every registration or release
  dropped the merged snapshot and dirtied the table, so each change walked the
  whole registry twice.
- **Fix** (`GuestDeviceAddress.cpp`, `GpuMemoryWriteback.cpp`): the storage
  write-back paths ask the registry whether a storage block overlaps a
  registered range (one ordered-map lookup under the registry lock) instead of
  scanning a merged copy of every range. GPU memory calls it under its own
  lock and the registry never calls GPU memory while it holds its lock, so the
  lock order stays one way. The device table's entries are kept as a vector
  sorted by guest base, updated when a chunk is imported or destroyed; a table
  rebuild copies that vector after the zero prefix instead of collecting and
  sorting every chunk. Chunks cover disjoint guest bytes, so an entry is keyed
  by its guest base and a duplicate or missing entry stops the emulator.
- **Verified:** unit tests pass (2463). In a 130 s beat 'em up run the
  registry functions and tree iteration no longer appear in a 25 s CP profile;
  that run reached gameplay at 79 s instead of the title screen, so the same
  scene was not measured before and after. Regression sweep with no stop on
  five titles (racing 59 fps, anime fighter 45 fps in a fight, isometric
  roguelike 58 fps, insect platformer sequel 60 fps, beat 'em up 19 fps in
  the intro).
- **Open:** a population change or a new registration still sends every
  physical range through `ImportPhysicalRanges`. The calls of
  `GuestDeviceAddressReleaseRangeQuiesced` from `release_direct_memory`
  (`Kernel/Memory.cpp`) grew from 178,000 to 918,000 per window on the title
  screen; whether the invalidation list accumulates was not checked. In
  beat 'em up gameplay (18-23 fps) 37% of the CP thread is
  `GpuMemory::FindBlocks` under the vertex-snapshot admission check
  (`TransientReadOnlyOverlapsAllowedLocked`).

## Restored retired tracker pages keep no identity (2026-10-24)

- **Observed** (beat 'em up, Intel A770, strict runs at the 60 fps present
  limit): in the intro cutscene `GpuMemoryCreateObject` held 44% of the CP
  thread, and about half of that was content hashing in `GpuMemory::Update`
  for ranges the dirty tracker had refused. A temporary counter (removed) showed about
  91,000 `RegisterRange` refusals per 60 s, all for the page-identity budget
  (524,288 pages), already on the title screen and with only about 5,750
  registered ranges. A table dump showed about 295,000 referenced pages and
  about 229,000 retired pages with a live token; nothing was revoked, so the
  2026-10-11 sweep of revoked identities freed nothing. The title allocates
  new resources at fresh addresses and does not unmap the old ones, so
  retired identities only accumulated.
- **Why retired identities were kept:** a guest write that faulted while
  the page was still armed can reach the handler after unregistration
  restored the page. The retired identity let that late fault restore its
  token and run again; without it the fault was reported as the guest's.
- **Fix** (`GpuDirtyPageTracker.cpp`, `VirtualMemory.cpp`): the protection
  operations gain an optional signal-safe host query, "does the host let this
  process write these pages now". On Linux it is
  `madvise(MADV_POPULATE_WRITE)`, which fails without a signal wherever a
  write would fault and is probed once at start (kernels before 5.14 reject
  it). A write fault that the tracked path does not claim runs again when the
  host grants the write: whatever removed the write is gone, and the access
  either succeeds or faults again for a real reason. Write faults are
  classified from the hardware error code on Linux; hosts without the query
  keep the old behaviour. With that rule, unregistration releases the
  identities of a run whose batched restore succeeded. A run whose restore
  failed keeps its identities and tokens, so a later write still restores the
  page. Released slots become tombstones; a tombstone followed by an empty slot
  (and the tombstones before it) becomes empty, in the page and block tables,
  so absent lookups do not lengthen with churn. That is safe because no probe
  chain continues past an empty slot.
- **Result:** registration refusals went from about 91,000 per 60 s to 0.
  Hashed bytes on the title screen fell from 8.8 GB to 3.1 GB per 60 s run
  (79,800 vs 117,500 calls). In the intro cutscene the same-binary A/B
  (release on vs off) gave 22.1 vs 20.6 fps between the same captures; this
  is one sample per side.
- **Verified:** unit tests pass (2463; one devtools process test failed once
  and passed on three reruns), including a focused case for released
  identities, failed restores and host-denied late faults; the existing
  late-fault case now runs through the real VM query. Regression sweep
  with no stop on five titles (racing 60 fps, anime fighter 48 fps between
  its last captures, isometric roguelike 57 fps, insect platformer sequel
  60 fps, beat 'em up title screen 56 fps), in line with the previous sweep.
- **Open:** storage textures are never retired while they hold writes
  (`GpuMemoryWriteback.cpp`, `FrameDone`): the beat 'em up creates about 18
  sprite-sized storage textures per cutscene frame at new addresses, and about
  11,000 stay live after 52 s, with 2.3 GB hashed at creation. The guest
  device-address registry follows them (about 11,000 ranges), and walks of
  that map (`MergedRanges`, `RebuildTable`, `ImportPhysicalRanges`) cost
  about 10% of the CP thread in tree iteration. Both need a proof that the
  storage contents are dead before anything can be released.

## Release-ordered snapshot lists instead of trees (2026-10-24)

- **Observed** (fishing title in game, Intel A770, CP-thread profile): the
  transient snapshot pool's free index cost about 4% of the CP thread.
  Every recording releases the snapshots it leased (`IndexFree`, 2.0%) and
  leases most of them again during the same recording, and each step
  inserted into and erased from two ordered maps (the per-usage
  size-and-release map and the pool-wide release map; tree erase 1.9%, plus
  node allocations).
- **Fix** (`TransientBufferPool`, `GraphicsRenderCommandBuffer.cpp`): release
  order only grows, so both release orders are intrusive lists. Free
  snapshots sit in one list per size, under a map from size to list; the
  first non-empty size at or above a request holds the answer at its head,
  which is the entry the previous size-and-release key chose. Empty sizes
  are dropped when a lookup passes them or when their last entry is
  destroyed.
- **Result:** in the same window of the scene (90-120 s) the tree erase
  share fell 1.86% → 0.33%, `IndexFree` 1.99% → 1.16% and `Capture`
  11.2% → 10.3% of the CP thread, about 2.4 points in total.
- **Verified:** unit tests pass (2462); regression sweep with no stop on
  five titles (racing 60 fps, anime fighter 47 fps, isometric roguelike
  60 fps, insect platformer sequel 60 fps, beat 'em up 18 fps in the intro cutscene),
  frame counts in line with the previous binary for the same scene.

## Attachment writes keep their own materialization (2026-10-24)

- **Observed** (fishing title in game, Intel A770, strict runs at the 60 fps
  present limit): render targets and depth buffers never reused the
  materialization cache; temporary counters (removed) showed 0 hits for
  about 0.9 million stores each. Every draw calls `ResetHash` on its
  attachment ranges, which invalidated every overlapping entry, including
  the attachment's own, so each of its about 1.8 attachment creates per
  draw went through `FindFast` and `Update` again.
- **Fix** (`GpuMemoryMaterializationCache.h`, `GpuMemory::ResetHash`): the
  invalidation names the writer by type and exact ranges and keeps only its
  entry; every other overlapping entry (a texture over the same memory, an
  object of the same type over different ranges) is still dropped. For the
  writer in the same submission `Update` does nothing, so the cached path
  does the same work as the fast path. The repeated-range shortcut records
  the writer, so a later plain invalidation of the range still scans every
  slot.
- **Result:** render target hits 0 → 83%, depth 0 → 88%, with no rejected
  hit. CP cost per draw, alternating the two behaviours every 5 s inside
  one run (another instance overlapped every sample): about 52.7 against
  54.0 µs per draw, about 2% and within noise.
- **Verified:** unit test for the writer entry, the dropped overlapping
  entry and a later plain invalidation; racing, fighter, roguelike, insect sequel and beat 'em up
  sweeps finish without a stop and with their captures; the fighter repeated
  without overlap holds its baseline (4394 frames in 100 s against 4405).
  Beat 'em up frame counts are bimodal on both binaries: runs whose boot
  lets the route reach gameplay render about 900 frames in 60 s, runs left
  on the title screen about 2100, so frame counts are compared only for the
  same scene.

## Descriptor set trim order and descriptor-miss attribution (2026-10-24)

- **Observed** (fishing title in game, Intel A770, strict runs at the 60 fps
  present limit, about 31.6-32.1 µs per draw): temporary counters (removed)
  showed about 37% descriptor-set hits per 100k lookups; about 62% of lookups
  missed only because a bound buffer had a different identity (textures,
  ranges and other fields about 0%). Most of those buffers are shared-pool
  snapshots (reused or newly captured), far fewer per-recording uploads.
  `TrimSets` took 4.1% of the CP thread, about 0.7% of it in a scan and
  partial sort over every live set.
- **Fix** (`DescriptorCache`, `GraphicsRenderDescriptor.cpp`): sets whose
  every use is tracked by a submission sit in a list ordered by last use,
  and a trim releases from its oldest end. The policy is unchanged; the scan
  and sort are gone.
- **Result:** `TrimSets` 4.1% → 3.5% of the CP thread (what remains is
  unindexing and deferred deletion of the released sets); 31.1-32.1 µs per
  draw against 31.6-32.1, within noise.
- **Excluded:**
  - keeping snapshots below the tracked-snapshot size in the release-ordered
    free index so their buffers keep their identity: hits 37% → 65%, but
    32.8 against 31.8 µs per draw, no gain;
  - binding read-only storage snapshots with the full entry range: hits
    unchanged, range differences were not the cause of misses.
  Descriptor-set misses are therefore not the dominant CP cost; binding work
  per draw (texture preparation, pixel-shader input analysis, snapshot
  capture) is.
- **Excluded, pixel-shader resource parse memo:** reusing the last eight
  `ShaderParseUsage2` results of a pixel program when user data, user SGPRs
  and layout seeds match and every recorded descriptor-table read returns the
  same words. In game it hit 46% of draws; 37% of misses differ only in the
  extended-user-data pointer SGPR pair, which the guest moves every draw.
  Gain about 0.5 µs per draw (31.3 against 31.6-32.1), within noise, for
  about 7 KiB per entry. Reusing a result across a moved pointer would need
  proof that the parse consumes the pointer only through that table read.
- **Measurement caveat:** a second emulator instance started during a run
  raised every per-draw cost of the fishing title by about 15% at once
  (22 → 15 fps, same draws per frame). Perf windows that overlap another
  instance are discarded.

## Transient snapshot pool: covering vertex snapshots and expiry (2026-10-24)

- **Observed** (fishing title in game, Intel A770, strict runs at the 60 fps
  present limit): the transient snapshot pool sat at its 512 MiB cap (64 MiB
  per recording, eight recordings) with about 770 entries. Temporary counters
  (removed) showed that 99.9% of new captures found no previous snapshot for
  their key, although 96% of those keys had been seen before: entries were
  recycled before their key came back. About 3 million captures in 130 s;
  vertex captures 33% (keys about 865 KB, about 19 KB read per draw), index
  27%, storage 40%.
- **Cause:** a vertex draw keys its snapshot by (base, size), and the size is
  the end of the records that draw reads. Per 1,500 binds there were 250-300
  distinct bases but 770-826 distinct (base, size) pairs over the same bytes,
  so one buffer held several overlapping snapshots, and 88% of the windows
  repeated in the next frame. Shifting the vertex offset instead is not
  possible: the vertex index feeds guest VGPRs directly.
- **Fix** (`TransientBufferPool`, `GraphicsRenderCommandBuffer.cpp`):
  - Vertex snapshots without a zero tail are keyed by base and usage only. A
    probe reuses the newest snapshot that covers its read window, compares
    the whole snapshot, and binds the snapshot's full range. A miss captures
    the union with the previous snapshot of that base when the union stays
    within the read-only transient limit and the admission check accepts it.
  - Free entries that still hold a snapshot sit in their own index ordered
    by release. A new capture takes, in order: an empty free entry, the stale
    entry of its own chain, an aged entry, a new entry while the pool is
    below its cap, and only then the least recently released snapshot.
  - Free snapshots not reused for 256 recordings are destroyed, at most four
    per capture, so the pool shrinks back after a scene change.
- **Result** (fishing title in game): 34.5-36.6 → 30.6 µs per draw
  (35.4 ms for 1,157 draws), about 24.8 fps, pool 420-512 MiB → 51 MB,
  uploads 1.3-2 → 0.34 ms per frame. Racing, anime fighter, isometric
  roguelike, insect platformer sequel and beat 'em up strict runs reach the
  same frame counts and fps as the same morning's baseline, captures match.
- **Excluded:** least-recently-released recycling alone (37.2 µs per draw:
  keys still did not cover each other); capturing whole vertex buffers (up
  to 818 MB per window); keeping released snapshots for 1,024 recordings
  instead of 64 (about 32 µs per draw, pool 71 MB: storage ring constants
  that come back hold new bytes, so the extra hits are mismatches).
- **Open:** storage captures still find no previous snapshot in about 96% of
  probes (ring constants); descriptor binding and pixel-shader input analysis
  remain the largest CP costs. 60 fps needs about 11 µs per draw.

## Fishing title CP cost per draw and an excluded usage memo (2026-10-24)

- **Observed** (fishing title in game, Intel A770, strict runs at the 60 fps
  present limit): 17-23 fps, about 1,150-1,490 draws per frame, command
  processor busy 40-55 ms per frame, 34.5-36.6 µs per draw. 60 fps needs
  about 11 µs per draw. The frame is bound by the command processor.
- **Profile** (frame-pointer sampler on the CP thread, in game; inclusive):
  descriptor binding 33% (descriptor-set lookup and creation 12%, texture
  preparation 10%, storage-buffer preparation 7%), transient snapshot capture
  16% (vertex buffers 8%, mostly copies and compares of guest bytes),
  pixel-shader input analysis 12% of which `ShaderParseUsage2` 9%, pipeline
  lookup 6.5%, GPU object creation 6.4%, the Vulkan driver 12%.
- **Counters** (temporary, removed): descriptor-set lookups hit 77-81%; the
  live-set count stays at the 65,536 limit, so the cache trims 8,192 sets at
  a time. The exact `ShaderParseUsage2` input (shader, all user SGPRs) repeats
  in 89% of pixel-shader calls over the whole run; the EUD pointer SGPR
  changes in 44% of consecutive calls of the same shader, so a key recurs
  about one frame later.
- **Excluded: exact memo of `ShaderParseUsage2`.** The result was stored with
  every input (SGPRs, user-data metadata, output seeds) and the guest
  descriptor words read through the reader seam, re-read and compared on
  reuse. Its output copies SGPR values, so the key cannot drop the EUD
  pointer. Hit rates: 45% with 16 results per shader, 61% with 128, 62% with
  a global LRU of 8,192. With the global LRU the in-game cost stayed at
  36 µs per draw (41.6 ms for 1,158 draws), against 34.5-36.6 µs before:
  recording and copying the 7 KB bind output on each miss cancels the hits.
  Not adopted.
- **Open:** the remaining levers are per-draw state that does not change
  between frames (descriptor sets, texture and vertex snapshots, pipeline
  lookup), not the usage parse alone.

## Compute queues on a compute-only family (2026-10-24)

- **Observed** (anime fighter, Intel A770, Mesa ANV, strict runs at the 60 fps
  present limit, about 38 fps in a menu scene):
  - The guest chains about 30 async compute submissions per frame. Each
    one is a single small dispatch followed by a label write that the guest
    polls before it builds the next one.
  - Temporary Vulkan timestamps (removed) put the CP and the GPU each about
    half of the frame busy, and both at once only 28% of it. An async
    submission made while a graphics batch was queued waited 4.7 ms for
    that batch to finish.
  - Cause: the A770 exposes one queue in its only graphics family (the AMD
    iGPU tested exposes one as well). Queue selection put every Kyty queue
    in that family, so all eight compute queues and the graphics queue were
    the same `VkQueue`, and the GPU ran their batches strictly in order.
    The record "Anime fighter: async round-trip latency" measured the chain
    but not this cause.
- **Change.**
  - When the common graphics family has a single queue and the device has a
    compute-only family, the compute queues are created there, up to eight.
    Hosts whose graphics family has several queues keep the old layout.
  - `GraphicContext` records the distinct families its queues use. Queues
    never transfer ownership, so with more than one family every image and
    buffer is created `VK_SHARING_MODE_CONCURRENT` across them. Cross-queue
    order still comes from the existing host waits on labels and fences.
  - A command buffer on a queue without graphics support records no graphics
    pipeline stage or access type. Layout transitions and the guest barrier
    helpers drop graphics access types there and wait on all of that queue's
    commands instead of graphics stages; those accesses ran on the graphics
    queue and are ordered by the host waits.
  - Dispatches no longer set graphics dynamic state: a compute pipeline has
    none, and `vkCmdSetLineWidth` is invalid on a compute-only queue.
  - Compute fills that would clear aliasing images still require the
    physical graphics queue and are refused on a compute-only queue, as on
    any host with distinct queues. No run below reached that refusal.
- **Measured** (Intel A770, strict runs, same route):
  - Anime fighter, agent counters over the same 40 s window 50-90 s into
    the run: 1,654 presented frames with the old layout, 2,010 with the new
    one (+21.5%); the last three 5 s windows moved from about 35 to about
    43 fps. An earlier experiment with the same layout read 49.3 fps against
    about 38 fps in a menu scene, with CP and GPU both busy 41% of the frame
    instead of 28%.
  - Fishing title (no async compute): 23.0 fps with the old layout, 22.1 fps
    with the new one, at a single in-game reading each. That is within run
    noise; `CONCURRENT` sharing showed no GPU cost there.
- **Validation** (Vulkan validation layer, errors only, 60-90 s each): no
  error on the anime fighter, racing, insect platformer sequel, fishing, beat
  'em up, isometric roguelike and 2D Unity action titles. The role-playing
  title uses async compute; its 20 `VUID-vkCmdPipelineBarrier-pImageMemoryBarriers-02819`
  errors (color-attachment access with compute-queue stages) led to dropping
  graphics access types, after which its run reports none. Only the fighter
  and the role-playing title recorded on the compute family.
- **AMD host** (Radeon iGPU, RADV, validation layer errors only, 90 s): the
  anime fighter reached its consent screen at 14.4 fps with correct output
  and no validation error. That run did not confirm that a compute-family
  queue recorded work before it ended.
- **Not verified:** async compute on the AMD host. The robot platformer records on this family and hits an open GPU timeout on the render engine, 9 of 11 hub starts against 0 of 2 on one family, with no cause separated; depth-aspect copies on this family are an open specification defect (`docs/titles/robot-platformer.md`, GPU job timeout).
- **Later (2026-10-30): compression cost of concurrent sharing.** On Intel
  before Xe2, ANV disables CCS compression, HiZ and fast clears for
  concurrent images when the device has more than one queue, so this layout
  runs every image uncompressed on the A770. A same-binary A/B on the robot
  platformer's dune route found no fps or per-draw GPU difference
  (`docs/titles/robot-platformer.md`, 2026-10-30 record); other titles are
  not measured.

- **Update 2026-10-30: gated on depth copies.** The family is now used only when the host
  declares `DEPTH_COPY_ON_COMPUTE_QUEUE` for every depth format it renders to, because depth
  storage planes are seeded and stored back through buffers around dispatches, which is otherwise
  invalid on a compute-only queue (924 copy pairs in a 200 s run of `PPSA21567 - Astro Bot`). Intel
  Arc A770 (Mesa 26.2.5) does not declare it, so it runs every queue on the graphics family again.
  Cost on that host is not settled: `PPSA04220 - JoJo's Bizarre Adventure: All-Star Battle R`, one
  150 s run per arm on the default menu route under heavy foreign CPU load, gave fps windows 60, 43,
  40, 34 with the gate and 58, 22, 26, 42 without it, which shows no loss and proves no gain. The
  story-scene measurement behind the earlier +21 % was not repeated.

## Early submissions at least half a millisecond apart (2026-10-24)

- **Observed** (sandbox title in the world, Intel A770, Mesa ANV, strict
  runs at the 60 fps present limit, agent counters 245-290 s into the run):
  - About 4300 draws per frame and about 380 submissions per frame: the GPU
    finished each eight-operation batch before the CP thread recorded the
    next one, so the idle check (see "Recorded work submitted while the GPU
    queue is idle") submitted every eight draws.
  - In CP-thread stack samples the submissions the idle check starts took
    about 7% of the thread, and the command-buffer `Begin` that follows each
    one (driver time and lease release) about 6% more.
- **Change.** An early submission also needs 0.5 ms since the processor's
  previous submission. At about 30 µs per submission that bounds their
  cost to about 6% of the CP thread, while the GPU waits at most 0.5 ms for
  the next batch.
- **Results** (same route and window, one run each):

  | Binary | CP per frame | Draws per frame | fps | Submissions per frame |
  | --- | --- | --- | --- | --- |
  | Before | 87-95 ms | 4200-4390 | 9.0-11.3 | about 380 |
  | After | 68-74 ms | 4260-4400 | 10.5-12.2 | 113 |

  - Regression runs at the 60 fps limit, no stops: the pixel cave
    platformer holds 60 fps and reaches frame 4446 at 100 s (4399 in the
    2026-10-22 record); the fishing title shows 20.2 fps at the dock (17.4
    before); the racing, card, beat 'em up and insect platformer sequel
    titles reach their usual screens at 58-60 fps.
- **Verification.** Unit tests (2459 passed) and the 74 graphics
  diagnostics integration tests pass.

## A draw after a dispatch starts a new command buffer (2026-10-23)

- **Observed** (sandbox title, boot, Intel A770, Mesa ANV 26.2.5, Xe kernel
  driver):
  - About 11 s into boot (presented frame 85-150), when the menu's
    post-process chain first runs, the graphics queue's job timed out in
    roughly half of the 30 s runs. The kernel logged a GuC engine reset of
    the render engine after its 640 ms preemption timeout, then
    `Timedout job`, and the next fence wait returned
    `VK_ERROR_DEVICE_LOST`.
  - The hung submission held the same chain each time: post-process draws,
    two dispatches, six draws and sometimes one more dispatch. Every earlier
    submission had completed. The validation layer reported no error.
- **Excluded.**
  - Loop bounds of the chain's pixel shaders. Their constant words were the
    same in every frame, including the hung one. The translated loops are
    bounded, and `V_CVT_I32_F32` saturates as on the guest GPU.
  - A missing dependency between recorded commands. A full
    `ALL_COMMANDS` memory barrier at every draw/dispatch transition still
    hung (frame 546).
  - Color compression. `INTEL_DEBUG=noccs` still hung (second run).
  - New command buffers at draw-to-dispatch transitions only. Still hung
    (frame 89).
- **Cause.** The hang needs a draw recorded after a dispatch in the same
  host command buffer:
  - ending the command buffer before such a draw avoided it in 8 of 8 runs;
  - `INTEL_DEBUG=reemit`, which makes the driver emit all graphics state at
    every draw, avoided it in 6 of 6 runs without any other change.

  Within one command buffer the driver keeps graphics state across its
  switch from the compute pipeline back to 3D and emits only the state that
  changed. On this host part of that state is not valid after the switch.
  The packet involved was not isolated; that needs a driver build.
- **Change.** The command processor submits its recording before a draw
  when a guest dispatch was recorded since its last submission. The next
  command buffer emits every graphics state again.
- **Verified.**
  - Sandbox title: 8 of 8 runs of 30 s without a hang (3 of 4 hung before).
  - Unit tests (2,459) and the integration and diagnostics tests (74).
  - 30 s strict runs at the 60 fps present limit, frames before and after:
    fishing title 1,442 / 1,438, insect platformer sequel 1,345 / 1,341,
    card title 1,479 / 1,473, racing title 1,455 / 1,453, beat 'em up
    493 / 524.
  - Racing title on AMD Raphael (RADV), 30 s: 1,456 / 1,462 frames.
  - Robot platformer, Intel, warm caches, 100 s: 986 frames at 26-33 fps
    with the change; 156 and 1,171 frames at 12-28 fps in the two runs
    without it. No measurable cost.
  - Full scripted routes of 22 titles on Intel (200-240 s each, 60 fps
    present limit): every title ran its whole route without a stop and
    reached the same gameplay captures as the previous sweep.
  - Beat 'em up, 110 s, perf snapshots every 26 s: 3,427 frames with the
    change against 3,340 without it. In combat the submissions per frame
    rose from 10.7 to 12.3 and the median frame time stayed at 41-42 ms.
- **Not verified.** Other Intel generations, and drivers other than Mesa
  ANV and RADV. The robot platformer's full 700 s route and the 2D Unity
  action title were not run with the change.

## Guest-window searches skip occupied spans (2026-10-23)

- **Observed** (role-playing title, boot, Intel A770): the first frame
  appeared after about 17.6 s, and a 30 s run presented 3 frames. One
  thread spent about 11.5 s of CPU in `mmap` under
  `mmap_in_guest_window`. With `KYTY_DEBUG_FLEX_ALLOC=1`, 78 of 79 window
  searches succeeded on their first attempt; one, a 64 MiB request with a
  16 KiB alignment and an occupied hint, took 33,554,433 attempts and
  landed 512 GiB above its hint.
- **Cause.** On Linux both window searches (private and shared mappings)
  stepped by the alignment and issued one refused fixed mapping per step,
  so an occupied interval cost one system call per aligned address inside
  it. The Apple shared search already skipped to the end of the occupied
  region.
- **Change.** When a fixed mapping is refused because the span is
  occupied, the search reads the kernel's sorted mapping list and resumes
  at the first aligned address whose whole span is free. Any other refusal
  ends the search, since it would repeat at every address. Requests larger
  than the window are refused up front.
- **Verified.**
  - The same request now succeeds on its second attempt, at the same
    address as before.
  - Role-playing title: 339 frames in 40 s (38 in 45 s before), and it
    reaches its initial settings screen within 30 s.
  - Unit tests (2,459) and the integration and diagnostics tests (74).
  - 30 s strict runs at the 60 fps present limit: fishing title 1,442
    frames, insect platformer sequel 1,345, card title 1,479, racing title
    1,455, beat 'em up 493. No stop.
  - The sandbox title's intermittent GPU hang about 11 s into its boot
    also reproduces on the previous binary, without this change.

## Proven one-word buffer fills recorded as transfer fills (2026-10-23)

- **Observed** (beat 'em up, title screen, Intel A770, Mesa ANV, Xe kernel
  driver, `INTEL_MEASURE` over about 440 frames): the GPU was busy for about
  20.8 ms per frame and the title presented about 45 fps.
  - 13.3 ms per frame went to five dispatches of the generic uniform-fill
    kernel (the 16-byte record form, one 32-bit word repeated), 2.6 to 3.7 ms
    each, four of them over 33 MB storage buffers.
  - 6.3 ms per frame went to the transfer fills that publish the same fills
    into the guest device-address view.
- **Cause.** Storage objects live in host-cached system memory, so the
  kernel's 16-byte stores cross PCIe on a discrete GPU, and every store also
  sets its page's flag in the write mask, in system memory as well. Temporary
  experiment (removed, never a candidate): with storage objects of 16 MiB or
  more in device-local, host-visible memory, the kernel took about 1.3 ms, so
  the page-flag stores alone cost about as much as the data.
- **Change.** When a dispatch is a proven full uniform fill whose words are one
  repeated 32-bit value, and the exact storage object of the range exists, the
  dispatch is recorded as a transfer fill of that object instead. A second fill
  sets every flag of the object's write mask, as the kernel's stores would, so
  the write-back that follows is unchanged. Barriers on both sides order the
  fill against earlier shader and transfer writes and every later access. Fills
  of other word patterns, partial thread groups or ranges without an exact
  storage object still execute the dispatch. Alias propagation and the
  device-address publication that follow the dispatch are unchanged.
- **Verified.**
  - Same route and frames: the fill dispatches disappeared, and transfer fills
    took 13.3 ms per frame (storage objects 0.75 to 0.86 ms each, device-address
    view 1.2 to 1.8 ms each). The GPU frame fell to about 16 ms, and the title
    screen holds the 60 fps present limit (frame 439 at 60.0 fps against
    frame 409 at 45.2 fps). The capture matches the earlier build.
  - Unit tests (2,459) and the integration and diagnostics tests (74).
  - Regression sweep, 30 s strict runs at the 60 fps present limit, frames
    presented: fishing title 1,434, insect platformer sequel 1,341, 2D Unity
    action title 1,233, card title 1,472, racing title 1,254, anime fighter
    1,490, isometric roguelike 1,152, preschool title 1,447, well platformer
    1,355. No stop.
  - The role-playing title presented 3 frames in 30 s: one boot frame took
    17.6 s, as on the earlier build. A 45 s repeat reached 38 frames at
    51 fps on the same loading screen as the earlier build.
  - The two titles that fill targets with this kernel every frame, 90 s strict
    runs with their recorded routes: the 2D Unity action title in gameplay
    (4,331 frames, 60 fps) without trails or a white scene, and the isometric
    roguelike in its first room (4,035 frames, 60 fps) with correct lighting.
- **Open.** Both fills still write the range to system memory over PCIe.
  Removing that cost needs storage objects in device-local memory with an
  explicit read-back for the CPU write-back.
- **Placement probe, excluded as a switch (2026-10-29,** `PPSA21567 - Astro Bot`,
  Intel A770 with resizable BAR, strict 480 s runs on the dune route). A
  temporary probe allocated storage data, write masks, the transient snapshot
  pool and vertex buffers in device-local, host-visible memory, with every
  other line unchanged.
  - Snapshot pool and vertex buffers (gw122): 0.7-1.3 fps for the whole run,
    which never left the boot scenes; the base run gw121 reached the dunes at
    8.9 fps. All four kinds (gw123): frame 100 after about three minutes.
  - The CPU reads mapped memory of these objects on hot paths, and reads of
    device-local memory over the BAR are uncached: the snapshot comparison
    against guest bytes, the index range of a snapshot, the uniform-block
    deduplication, and the write-back page comparison and adoption.
  - GPU time per kernel rose 1.5-4.8x against the same scenes of gw121. This
    does not measure placement: at 1 fps the GPU runs mostly idle, and its
    clock is not controlled.
  - For storage data, write masks and the snapshot pool, placement can only
    follow a change that moves every CPU reader to guest memory or a host-side
    copy. Vertex buffers have no CPU reader, but they were only tested together
    with the snapshot pool, so their placement alone is not excluded. The GPU
    gain is not measured.
  - Later (2026-11-15): for one title's heaviest compute kernel, whose storage
    inputs are small read-only per-submit copies, device-local copies bound in
    their place gave no gain above about 1.2-1.3x per thread group at small
    group counts ([robot platformer](../titles/robot-platformer.md)).
    On the same route no program bound a storage object, the class this probe
    moved; system-memory storage is in-place guest imports and small copies.
    A device-local shadow of the largest exposed program's descriptor-bound
    slots, with written slots copied back after the dispatch, left its cost
    unchanged at the one matched moment (1.25 against 1.24 ms per call).

## Crash evidence read only for a reported fault (2026-10-23)

- **Observed** (isometric roguelike, boot into its first load, Intel A770,
  warm shader caches): a kernel call-chain sample of the guest worker thread
  that writes most write-tracked pages put 341 samples in `getpid` and 313 in
  system-call entry for `process_vm_readv`. The POSIX signal handler read
  1 KiB of the faulting thread's stack for every SIGSEGV before offering the
  fault to the write-tracking and demand-mapping handlers, which handle it
  and resume. The Windows exception handlers copied the stack the same way.
- **Change.** The signal and exception contexts hold the registers only. The
  stack, and with crash memory enabled the memory windows its words point
  to, are read when a fault is reported: in `FatalFault`, on a copy of the
  context, and on the SIGILL path. A context that already carries a stack
  keeps it.
- **Verified.** The crash-report unit test (stack and memory windows), the
  unit suite (2,459 tests) and the integration and diagnostics tests (74).
  Same route: neither call appears in the worker's profile any more, and its
  CPU time fell from 4,317 ms to 3,953 ms. The number of tracked-page faults
  changes between runs, so the total kernel samples (12,276 and 11,282
  before, 11,331 after) do not compare.
- **Not verified.** The Windows change was not built or run on Windows.

## Direct-memory windows imported as pinned dma-bufs (2026-10-23)

- **Observed** (isometric roguelike, boot into its first load, Intel A770,
  Mesa ANV, Xe kernel driver, warm shader caches):
  - The title stopped at its first load in 4 of 4 runs (and in most runs
    before them), with a guest-thread write to address 0x40. The guest
    allocates its staging pool (2 x 256 MiB) and the allocation failed:
    its list of pending uploads kept growing because the render thread's
    frame took too long, while the loader queued bursts of about 533 MiB
    in 320 ms.
  - The render thread waited in the graphics submit for the command
    processor to decode its batch. The submit contract (above, "A graphics
    submit returns after its batch is decoded") requires that wait.
  - A kernel call-chain sample of the command-processor thread over the
    whole run: 2,579 samples (250 us each, about 0.65 s) in the Xe exec
    ioctl, 2,233 of them re-validating host-pointer imports
    (`xe_vm_userptr_pin` > `drm_gpusvm_get_pages` > `hmm_range_fault`,
    then IOMMU mapping). Creating the imports took 204 samples.
- **Cause.** Direct-memory windows (up to 64 MiB each) were imported as host
  pointers. Their pages stay movable, so every host migration or reclaim of
  one page invalidates the whole import, and the next submission walks and
  maps the whole window again. During the load the host migrated 137,509
  pages (537 MiB) in 20 s through proactive compaction
  (`compaction_proactiveness` 20) while it was also swapping.
- **Change.** The import probe prefers a dma-buf of the backing (through
  `/dev/udmabuf`), which pins the window's pages, and keeps the host pointer
  for hosts that cannot export one. Devices that refuse shared host pointers
  already took the dma-buf path. Guest releases inside a pinned window were
  already zero-filled instead of discarded.
- **Verified.**
  - Command-processor thread, same route: 302 samples in the exec ioctl and
    none re-validating imports; kernel time 2,310 samples against 5,411.
  - The roguelike ran 5 of 5 runs without stopping. A 40 s run presented
    1,611 frames, at 60 fps (limited) after the load, with p99 frame time
    falling to about 45 ms, and its capture shows the title screen.
  - Unit tests (2,459, including 14 device-address tests that now import
    through dma-bufs on this host) and the integration and diagnostics
    tests (74).
  - Regression sweep, 30 s strict runs at the 60 fps present limit, frames
    presented: fishing title 1,430, insect platformer sequel 1,328, 2D Unity
    action title 1,237, card title 1,471, racing title 1,243, anime fighter
    1,488, beat 'em up 318 (still loading at 30 s). No stop and no import
    failure.
  - Beat 'em up, 40 s from boot, host pointer against dma-buf: 542 against
    761 frames presented; frame time p50 72 against 25 ms, p95 130 against
    117 ms, p99 363 against 188 ms.
- **Excluded earlier for the same stop:** a higher cgroup memory ceiling,
  `MADV_HUGEPAGE` on the backing, a lost condition-variable wake-up,
  populating all GPU-visible memory up front (the import blocked decode and
  grew memory by 3.6 GiB), populating the CPU staging memory, userfaultfd,
  and a faster 64 KiB detile on its own. A warm shader cache alone did not
  remove it either.
- **Open.**
  - The guest's own tiler thread spends most of its time in first-touch
    faults on direct memory (`shmem_fault`, page clearing) and in the
    write-tracking signal path (`mprotect` TLB shootdowns); the crash
    evidence reads in that path were removed (record above).
  - Hosts without access to `/dev/udmabuf` keep the host-pointer path and
    its re-validation cost.

## Populated direct-memory pages read from the backing's extents (2026-10-23)

- **Observed** (isometric roguelike, boot into the first load, Intel A770,
  Mesa ANV, Xe kernel driver, warm shader caches):
  - Preparing the guest device address table took about 3.6 ms per call
    while the title loaded, and 68 ms for the first call.
  - A kernel call-chain sample of the command-processor thread put about
    40% of its CPU in `mincore` over the guest's physical views
    (`filemap_get_entry`, `xas_load`, `__mincore_unmapped_range`): each
    call asked the page cache, page by page, which pages of the views were
    present.
- **Change.** Physical ranges ask the direct-memory backing itself which
  pages hold data: `SEEK_DATA`/`SEEK_HOLE` over the backing walks its
  extents instead of every page. A page counts as populated once any view
  touched it and stays so until the guest releases it, which is the same
  set `mincore` reported for the views. Flexible memory keeps `mincore`.
  Windows hosts report every page populated, as section views commit
  their pages when mapped.
  - A physical range is now resolved before the query. A range without
    direct memory behind it fails the import with a message instead of
    importing nothing.
- **Verified.**
  - Unit test for the extent query (populated pages 1, 2, 5, 6; queries
    inside, between and past them), the unit suite (2459 tests), the
    integration and diagnostics tests (74) and the emulator boundary gate.
  - Isometric roguelike, same route: preparation fell to about 1.3 ms per
    call and the first call to 45 ms; command-processor time over the load
    was 173 ms for 129 batches against 264 ms for 99 before.
  - Regression sweep, 30 s strict runs at the 60 fps present limit, frames
    presented: fishing title 1,349, insect platformer sequel 1,296, 2D Unity
    action title 1,198, card title 1,443, racing title 1,178, anime fighter
    1,494, beat 'em up 357. No stop and no import failure.

## `sceKernelSleep` sleeps whole seconds (2026-10-23, found by inspection)

- **Contract.** The published SDK header declares
  `sceKernelSleep(uint32_t seconds)`, and two independent implementations
  sleep that many seconds.
- **Defect.** The HLE passed the count to a millisecond sleep, so a guest
  that slept one second resumed after one millisecond.
- **Change.** The sleep converts seconds to nanoseconds in 64 bits and
  records a `Sleep` wait for the thread diagnostics, as `sceKernelUsleep`
  does.
- **Verified.** Kernel unit tests pass. No run has been observed calling
  this export, so no title result changes are claimed.

## Stencil test without a stencil format (2026-10-23)

- **Observed.** The insect platformer sequel (one draw per run) and the robot
  platformer (8 per run, limited by the log cap) left
  `DB_DEPTH_CONTROL.STENCIL_ENABLE` set while `DB_STENCIL_INFO.FORMAT` was 0
  (`STENCIL_INVALID`). An earlier read-only capture recorded both depth and
  stencil formats as zero, with both stencil base addresses zero. The validator
  classified this as a missing stencil read base and logged a warning per draw,
  while the backend already bound no stencil plane
  (`ResolveEffectiveStencilFormat` returns 0 for format 0), and Vulkan leaves
  coverage unmodified without a stencil attachment.
- **Evidence.** The register enum names format 0 `STENCIL_INVALID`. A host GL
  driver for the same GPU family programs `STENCIL_ENABLE` from the
  depth-stencil state alone and writes `STENCIL_INVALID` when the framebuffer
  has no stencil, relying on the depth block to ignore the test (GL: "as if the
  stencil test always passes").
- **Change.** `ValidateStencilPlane` returns `Inactive` for format 0 regardless
  of enables and base addresses. The separate "stencil format 0" warning was
  removed as unreachable. The unit test
  `IgnoresStencilControlWithoutStencilFormat` covers an enabled test, a clear, a
  stray write base, and format 1 still reporting a missing read base.
- **Also in this change set.** Warnings removed or narrowed for supported
  states: 48-bit vertex-stream storage bases (the shader consumes the full
  base), `Z_16` depth format (mapped to D16), and mipmapped 64 KiB-tiled color
  targets (described as a mip chain). Untiled mipmapped targets and unmapped
  depth formats still warn.
- **Verified.** Emulator unit suite 2457 passed; integration and diagnostics
  tests 74 of 74; `check_emulator_boundaries.py` clean.
- **Sweep.** Strict, 45 s per title, 60 fps present limit, Intel A770 host:
  fishing title 1321 frames at 60 fps, insect platformer sequel 1315 at 60,
  card title 1467 at 60, 2D Unity action title 1169 at 47 (a point sample
  during its level load). All stop=none, and the stencil, 48-bit base and
  depth-format warnings no longer appear.

## Collector context requests delivered only at safe points (2026-10-23)

- **Observed** (fishing title, the intermittent frame-3 boot hang recorded
  under "Index snapshots over linked surfaces", host stacks at the stall):
  - The title's IL2CPP collector installs a handler for exception 30
    (`sceKernelInstallExceptionHandler`) and stops the world by raising it
    on each thread (`sceKernelRaiseException`, reached through the platform
    utility's thread-context request). The handler stores the interrupted
    stack pointer, posts the suspend semaphore and waits on an event flag
    until the world restarts.
  - The host signal that carried the request could land while the thread
    ran emulator code holding a host lock. In the captured stall the thread
    held the virtual-memory lock inside a guest-memory copy; the handler's
    event-flag wait took the same non-recursive lock to record its guest
    callers, so the thread deadlocked with itself and the collector waited
    for an acknowledgement that never came.
  - Any host lock has the same problem: the handler keeps it for the whole
    collection, and every thread that needs it stops.
- **Approach.** Collected runtimes suspend a thread only at a safe point:
  while it runs managed code, or while it blocks in a wait the runtime
  declared safe. A suspension that lands anywhere else is deferred until the
  thread reaches one. Kyty applies the same rule to guest code and host waits.
- **Change.**
  - The loader and the kernel record executable guest memory in
    `GuestCodeRanges`: the segments of every loaded program and the mappings
    the kernel makes executable. It is a page-interval set with a lock-free
    `Contains` that a signal handler can read. Adding a range merges it with
    the ranges it touches; removing one trims or splits them. Map, protect,
    unmap, cut, decommit, reserve and the destructors keep it current, and the
    runtime linker's executable-address check uses it.
  - `PthreadContext.cpp` owns the handshake. A request sets a per-thread
    pending bit and signals the thread. The signal runs the guest handler
    only when the interrupted instruction is guest code, or when the thread
    is stopped at the boundary of a blocking system call inside a
    `PthreadInterruptibleScope` whose first argument names the declared wait
    object. Scopes that hold no host lock at all accept any system call.
    Otherwise the handler records the address (`context_deferred_rip`) and
    arms a one-shot 100 µs per-thread timer that sends the signal again.
  - Declared safe waits: guest semaphores, event flags, event queues, POSIX
    semaphores, condition-variable sleeps and the mutex reacquisition after
    them, contended mutex and rwlock acquisitions, address waits,
    static-initialisation waits, sleeps, joins, blocking socket calls and
    the socket-close drain.
  - On Linux `Core::CondVar` sleeps on a sequence word that every signal
    advances, so a signal never waits for a waiter. glibc's condition
    variable before 2.41 can make a signal wait until earlier waiters drop
    their group reference, and a waiter stopped inside its wait keeps that
    reference for the whole collection. The address waits, the
    static-initialisation and once waits and the socket and epoll close
    drains moved from `std::condition_variable` to `Core::CondVar`; an
    address wake signals at most the registered waiters.
  - Guest condition variables no longer use glibc's either. Each one has a
    state with a `Core::Mutex`, a `Core::CondVar` and a generation that
    every signal advances under that lock. A signal therefore wakes only
    threads that were already waiting, never waits for a waiter, and takes
    no lock when nobody waits. The lock is never held across a sleep, so no
    stopped thread holds it.
  - Waiters keep the state through a `shared_ptr`. Destroying a condition
    right after a broadcast, which POSIX allows, frees nothing the woken
    threads still use, so destroy returns at once. Destroying one that still
    has blocked waiters is undefined; glibc's destroy blocked on them for
    good.
  - Timed waits read the condition's clock between sleeps. The monotonic
    clock therefore works on every host, and the host `pthread_condattr_t`
    is gone.
  - Requests coalesce: one raised while another is pending or running is
    answered by that delivery, or by a new delivery right after the handler
    returns. A request for a created thread that has not started is
    delivered when it starts; a thread that exits takes its pending request
    first; a thread that has exited answers `ESRCH`.
  - The guest handler runs on a trampoline stack and returns through
    `rt_sigreturn`, so an interrupted restartable system call resumes as it
    would without the request. One trampoline stack and one retry timer per
    pooled thread replace the 1 MiB stack allocated per request, so the
    stack retention noted under "Host context requests" in the history is
    gone.
  - The wait scopes record guest callers by reading the thread's own guest
    stack, without the virtual-memory lock.
  - `kyty_agent threads` reports `context_pending`, `context_running` and
    `context_deferred_rip` (`docs/agent-tools.md`).
- **Verified.**
  - Three real-signal unit tests replace the overlap test: requests reach
    sleeping threads (two raisers, 200 requests each, exact handler counts,
    `ESRCH` after the join); a request waits for a safe point (no delivery
    during 20 ms of host-code spinning, delivered once the thread sleeps);
    a request interrupts guest code (a page registered as guest code). Each
    passed 8 of 8 runs.
  - Emulator unit suite 2449 passed, 11 skipped; integration and
    diagnostics tests pass, with the archive check taught the new source.
  - Strict runs at the 60 fps present limit: the fishing title reached the
    dock in 3 of 3 boots (1790-1884 frames in 45 s, 22-26 fps). Its end
    snapshot shows no thread pending and one deferred request that was
    delivered later. The insect platformer, its sequel, the preschool title
    and the 2D Unity action title, all IL2CPP, held the 60 fps limit for
    45 s each with no stop.
  - Condition signals: a standalone reproduction holds a waiter in a signal
    handler inside its wait, signals once, adds a second waiter and signals
    again. With glibc 2.36 the second `pthread_cond_signal` stayed blocked
    until the held waiter resumed (1000 ms); the sequence-word design
    returned after 1.1 ms; with glibc 2.44 both returned. The unit test
    `ConditionSignalDoesNotWaitForStoppedWaiter` runs that sequence on
    `Core::CondVar` through a held context handler (20 of 20 repeats); CI
    runs it on Ubuntu 24.04 (glibc 2.39). Emulator unit suite 2450 passed;
    the fishing title was interactive at 60 fps after 45 s and the four
    IL2CPP titles ran 45 s each with no stop.
  - Guest condition variables:
    - `GuestConditionSignalDoesNotWaitForStoppedWaiter` runs the same
      sequence on guest conditions, with the collector's signal coming from
      another thread. It passed 20 of 20 repeats.
    - The recursive-mutex wait and timeout tests pass, and the emulator
      unit suite passed 2451 tests.
    - Strict 45 s runs at the 60 fps limit, none of which stopped:

      | Title | Frames | fps |
      | --- | --- | --- |
      | Fishing title | 1293 | 60 |
      | Insect platformer sequel | 1338 | 60 |
      | 2D Unity action title | 1229 | 43.8 |

      The 2D Unity action title's fps is a point sample. Earlier runs of the
      same build read 45-60 at the same frame count.
- **Second pass** (same day): the guest-reachable waits and host locks
  found by a review of every wait site are now safe points.
  - Host locks that a thread may keep while it runs guest code are taken
    through `PthreadLockAtSafePoint` or its shared variant, which tries the
    lock and otherwise blocks inside a scope covering the mutex object: the
    NGS2 system and dispatch locks, the locale facet lock, the AV player
    decoder lock and the video-out registration lock.
  - The module linker no longer runs initializers under its lock. A provider
    loaded for a lazy import is relocated and marked pending under the
    linker lock. Its `module_start` runs outside the lock at the next module
    start or lazy bind into it, and a concurrent caller waits at a safe point
    until the starter finishes. Admission now takes the linker lock instead
    of a second lock that relocation took in the opposite order. A failed
    start is logged and recorded as a rejected lazy load; the provider stays
    loaded, as after `sceKernelLoadStartModule`.
  - NGS2 callbacks produced while a thread holds any system lock are queued
    per thread and run once it releases its last one, so a callback never
    runs under a lock that another system's renderer may wait for.
  - The locale facet lock is recursive: a facet destructor that re-enters
    the copy or add-facet operation on the same thread no longer deadlocks.
  - Declared waits: GPU ring submit, done and idle waits, decode completion,
    submission publication, window initialization, the video-out access,
    materialization, registration and flip lifecycle gates, `WaitFlipDone`,
    the application heap's startup wait, Videodec2 decoder removal, the AV
    player decoder joins and the 3D audio port push.
  - The GPU admission gate stays held across the drain of an unmap or
    protection change, because the drain must finish before the mapping
    changes. Taking the gate and the ring waits under it are safe points,
    because GPU work may wait on memory that a stopped guest thread writes
    later. A thread stopped in such a drain keeps the gate, so guest code
    that runs while the world is stopped must not submit GPU work or unmap
    memory.
  - POSIX semaphores are shared with every caller. Destroy wakes blocked
    waiters, which fail with `EINVAL` as a call on an unknown semaphore
    does, instead of freeing the object under them.
  - Verified: `ContextRequestReachesLockWaiter` (std and recursive
    mutexes), `StandardSamplerDefersCallbacksWhileAnotherSystemIsLocked`
    and `PosixSemDestroyWakesBlockedWaiter` pass; emulator unit suite 2453
    passed, integration and diagnostics tests 74 of 74. Strict 45 s runs at
    the 60 fps limit, none of which stopped:

    | Title | Frames | fps | End state |
    | --- | --- | --- | --- |
    | Fishing title | 1169 | 23.0 | 3D title menu (earlier build: autosave notice) |
    | Insect platformer sequel | 1323 | 60 | interactive |
    | 2D Unity action title | 1203 | 46.8 | interactive |
    | Card title | 1461 | 60 | interactive |
- **Third pass** (same day): guest-code tracking, audio and thread fixes,
  guest exit and one shader translation.
  - Executable guest mappings are tracked as guest code (above).
  - Audio output waits for host pause at a collector safe point before taking
    the AudioOut2 mutex, and AudioOut2 sleeps are interruptible.
  - AudioOut2 context pushes queue the mixed grain under the context lock and
    pace to the host sink after releasing it (`HostAudio::AudioOutQueue` queues
    without waiting; `AudioOutOutputs` queues and then waits in an interruptible
    scope), so a thread stopped at that safe point no longer holds the AudioOut2
    lock; the audio-input pacing wait is a safe point too.
  - pthread mutex, cond and rwlock calls return `EINVAL` for unusable objects
    instead of dereferencing null. Hard-coded address traces and a fixed 50 ms
    sleep in the async memory thread were removed; the blocked-waiter record
    that feeds `kyty_agent sync-waits` stays.
  - pthread rwlock attribute calls return `EINVAL` for a null or uninitialized
    attribute.
  - AudioOut2 pushes that fail after host audio shutdown no longer warn. The
    "host submit failed" lines at the end of every run came from the process
    shutdown closing the host sinks, not from a host sink fault.
  - Wait records name the first return address inside guest code as the
    caller.
  - `v_cvt_pk_u8_f32` is translated: NaN to 0, saturate to [0, 255], truncate,
    with the byte selected by `S1[1:0]`. Clamp, omod and op_sel are refused.
  - Guest exit runs the guest `__cxa_atexit` list (`atexit` shares it, newest
    first), flushes streams, shuts subsystems down and ends with `quick_exit`.
    The kernel `_exit` NID and window close end the same way without guest
    handlers. Host `atexit` handlers and static destructors no longer run while
    guest threads are alive.
  - Verified: emulator unit suite 2457 passed; integration and diagnostics
    tests 74 of 74; `check_emulator_boundaries.py` clean. Strict sweep, 45 s
    per title, at the 60 fps present limit on an Intel A770 host:

    | Title | Frames | fps | Stop |
    | --- | --- | --- | --- |
    | Fishing title | 1298 | 60 | none |
    | Insect platformer sequel | 1325 | 60 | none |
    | 2D Unity action title | 1217 | 60 | none |
    | Card title | 1468 | 60 | none |

    The 2D Unity action title's first sample read 8.2 fps, a load hitch with
    249 ms since the last present; its rerun held 60 fps. The fishing title was
    23 fps before this pass at the same point.
    The AudioOut2 pacing, rwlock-attribute and shutdown items landed after
    this table; the sweep in "Stencil test without a stencil format" covers
    them.

## Transient snapshots shared by a command pool's command buffers (2026-10-23)

- **Observed** (fishing title, dock in gameplay, Intel A770, Mesa ANV,
  strict runs at the 60 fps present limit, segments perf-4 and perf-5):
  - Each command buffer owned its transient snapshot pool. Since the early
    submission of 2026-10-22 a frame spans 130-150 command buffers, so a
    guest range that many of them bind was captured and uploaded again in
    each one. 61% of snapshot probes reused an entry.
- **Change.**
  - The command buffers of one command pool, one per submission slot, share
    one snapshot pool behind a mutex. A recording leases every entry it
    binds; the entry returns to the free index once the last recording that
    leased it is reset or freed.
  - Among free entries of the same size the earliest-created one is handed
    out, so a frame that repeats the previous frame's captures binds the
    same buffers and hits the descriptor sets keyed by them.
  - The shared pool's byte and entry limits are the per-recording limits
    times the eight recordings that can be in flight, the same total as
    eight private pools. Host-only uploads stay in each command buffer's own
    pool, so the reserve that kept room for them next to the snapshots is
    removed.
- **Results** (per draw, segments perf-4 and perf-5; descriptor-set misses
  from a temporary counter, not committed):

  | Snapshot pool | Reuse | Uploads | Upload bytes | Upload time | Set misses | Resource binding |
  | --- | --- | --- | --- | --- | --- | --- |
  | Per command buffer (before) | 61% | 3.65 | 22-23 KB | 2.5-2.6 µs | 33% | 13.1-13.5 µs |
  | Shared, release order | 71% | 3.0 | 15-17 KB | 1.9-2.0 µs | 53% | 13.2-13.6 µs |
  | Shared, earliest-created first | 71-72% | 2.9-3.0 | 15-19 KB | 1.8-2.1 µs | 10% | 10.9-13.8 µs |

  - Snapshot compares rose from 0.3 to 0.5-0.65 µs per draw, because more
    probes find an entry to compare.
  - End to end the fishing dock stayed within run-to-run noise: 26-32 µs
    per draw in three runs with the change, 28-32 in three runs before.
    Segments of different runs land on different game states.
  - Card title (gameplay, single runs without the limit): reuse went from
    24-32% to 28-35% and uploads from 1.73 to 1.61 per draw, at 15 µs per
    draw either way. It has about 5 submissions per frame, so little to
    share. At the 60 fps limit it holds 60 fps at 13-16 µs per draw, with
    descriptor-set creates at 1.2% of lookups (same temporary counter).
- **Excluded.**
  - Handing out free entries in release order (the first shared version):
    a recaptured range landed on an arbitrary buffer, so descriptor-set
    misses rose from 33% to 53% and the descriptor finalize from 3.4 to
    4.1 µs per draw.
  - Handing a recaptured range the free entry that last held it: also 53%
    misses; the guest rotates its constant-buffer addresses (see the
    transient-pool affinity exclusion of 2026-10-22).
  - Limiting early submission to one per millisecond, with private pools:
    27-29 µs per draw and 74-80 submissions per frame, against 28-30 and
    146 with every early submission. Turning early submission off gave
    24-26 µs per draw with 54-56 submissions, but the cave platformer needs
    it (see "Recorded work submitted while the GPU queue is idle").
- **Open.** A submission costs the CP thread about 30 µs: `Begin` with its
  kernel time (about 2% of the thread), the queue submit (about 1.3%) and
  the lease release (about 1.1%). At 120-150 submissions per frame the
  submissions the idle check starts are about 10% of the fishing dock's CP
  thread.
  In `PPSA17221 - Minecraft` while the player walks (2026-11-11, one run with
  temporary timers, 120 ms frames) the check runs after every draw: 127
  submissions per frame at 32 µs each (4.1 ms, 3.4% of the frame) and 939
  completion polls at 2.8 µs each (2.6 ms), of which the fence-status call is
  1.47 µs.
- **Verification.** Unit tests (2447 passed, 11 skipped), the 74 graphics
  diagnostics integration tests and `check_emulator_boundaries.py` pass.
  Strict runs: the fishing title reaches the dock and its capture renders
  correctly; the cave platformer holds 59-60 fps at the 60 fps limit; the
  card title plays at the limit.

## A graphics submit returns after its batch is decoded (2026-10-23)

- **Contract.** A graphics command-buffer submit returns to the guest only
  once the command processor has decoded the batch. The ring snapshot covers
  the command words only. Titles rewrite memory those commands point to,
  such as descriptor tables embedded next to the commands, as soon as the
  submit returns.
- **Evidence (card title, Intel A770, Mesa ANV, strict run).**
  - An experiment returned from submit at once. Each queue took an order
    ticket instead, and decode honoured the guest's order across queues.
  - The card title then stopped at boot every time, in the vertex input
    layout check (`unsupported vertex input layout: resources=3 buffers=2`).
    The vertex-buffer descriptors it read held floating-point constants
    (`0xbf800000`, `0x3f800000`): the guest had already reused that memory.
  - With the decode wait, the same build boots and plays at about 320 fps.
- **Consequence.** Overlapping guest work and decode needs a snapshot of the
  memory the commands reference, not a submit that returns early. The order
  gate is excluded; `docs/titles/anime-fighter.md` has its frame-rate result.
- **Data buffers (2026-11-11, `PPSA17221 - Minecraft`, one world run).** No
  storage or index range a draw read had changed when its submission
  completed: about 166,000 checked, and a write made by hand was detected
  every time (`docs/titles/sandbox.md`, "Read-only binds"). One title; the
  descriptor-table reuse above still stands.
- **Later submits (2026-11-12, three titles).** Within one following submit no
  descriptor table had changed; the sandbox title rewrites them two submits
  later, and vertex and index copies change within one ("Guest rewrites of
  what a batch read, one and two submits later").

## Compute ring runs copied in bytes across the ring end (2026-10-23)

- **Defect.** When a run of compute packets crossed the end of the ring, the
  copy into the internal buffer counted bytes instead of dwords. Three
  quarters of the run then decoded stale words from an earlier wrap.
- **Found by reading** the ring code during the order-gate experiment. No
  run was seen to fail from it.
- **Change.** Both halves are copied as dwords.
- **Verified.** Build, unit and integration tests, and 10 fishing-title
  boots on the fixed build.

## Decoded video frames delivered after a decode error (2026-10-22)

- **Found by reading the decoder** while a logo video of the 2D Unity action
  title stayed on one frame. That freeze did not repeat, so this path is not
  confirmed as its cause.
- **Defect.**
  - A decode error marks the decoding as done but keeps the queued frames.
  - The non-blocking and blocking reads refused every frame once the decoder
    status was an error.
  - End of stream needs an empty queue, so the stream could not end: the
    player stayed on its last frame and neither looped nor stopped.
- **Change.** The reads drain frames decoded before the error. The stream
  then ends as on a normal end of file: a looping player tries to rewind,
  which fails on a failed decoder, and the player stops.
- **Verified.** A strict run of the 2D Unity action title still plays its
  logo video and loads the first level. A decode error was not injected.

## Recorded work submitted while the GPU queue is idle (2026-10-22)

- **Observed** (pixel cave platformer, gameplay room, Intel A770, Mesa ANV,
  Xe kernel driver):
  - A frame is about 4.7 ms of guest CPU, then about 3.5 ms of command
    processing, then about 15 ms of GPU work. The main command buffer was
    submitted only at the end of the batch, so the GPU stayed idle while
    the batch was decoded.
  - GPU timestamps (temporary, not committed) put the 3840x2160 uniform
    fill at about 4.5 ms of the frame and the final 4K render pass at
    1-2 ms. The GPU clock averaged about 1840 MHz, so it was not
    downclocking.
  - Excluded: skipping the per-draw full barriers (temporary, invalid as a
    fix) moved gameplay only from about 52 to 58 fps; render passes still
    split once per draw by another path.
- **Change.**
  - Once eight draws or completed dispatches are recorded since the last
    submission, the graphics queue checks after every further operation
    whether all its submissions have completed. If they have, it submits
    what is recorded so far and keeps recording into the next slot.
  - A plain label store that a later `WAIT_REG_MEM` waits on may now sit in
    an already submitted command buffer of the same queue. The consolidation
    predicate accepts any producer on the same queue, since queue order and
    its fence publish the store either way.
- **Results** (strict runs, `KYTY_RUN_PERF=1`, segment metrics):

  | Title (segment) | Before | After |
  | --- | --- | --- |
  | Pixel cave platformer (gameplay) | 52 fps, 19 ms median | 62-64 fps, 16 ms median |
  | Insect platformer sequel (26-52 s) | 158 µs/draw, 4.8 ms/frame | 121 µs/draw, 3.7 ms/frame |
  | Racing title (race) | 39.4 µs/draw | 39.9 µs/draw |
  | Card title (gameplay) | 22.4-22.8 µs/draw | 24.2-27.4 µs/draw |

  - The racing title, the roguelike platformer and the preschool Unity title
    reach their menus earlier, so routes timed by wall clock land on other
    screens. The racing title still reaches the race and the roguelike its
    first room; compare game state, not frame counts, across this change.
  - The card title pays 6-20% per draw; it stays near 180 fps. Stack samples
    spread the cost over transient snapshot churn per command buffer
    (`TransientBufferPool::UnindexSnapshot`, `Acquire`, tree erases).
  - Excluded: probing every 32 operations inside an open render pass kept
    the card title at its old cost but returned the cave platformer to
    about 50 fps, with more fence waits per frame.
  - No run hit the extended consolidation (`wait_reg_mem_queued_producer`
    stayed 0).
- **Correction (2026-10-23).** The first commit checked only on every
  eighth operation, while the results above were measured with the check
  after every operation. With the committed check the cave platformer stayed
  at 44-50 fps (21-22 ms median): 5 submissions and 4.3 ms of fence waits
  per frame, against 7 and 1.0 ms with the measured variant. The check now
  runs after every operation once eight are recorded. A strict run at the
  60 fps present limit holds 59-60 fps with a 17-18 ms median, 1.4-2.1 ms
  of fence waits and 5.7 submissions per frame, and reaches frame 4399 at
  100 s against 3899. The check costs a fence query per operation only
  while the GPU is busy: in a 20 s CP-thread sample of the fishing title's
  dock it took about 0.1% of the thread. The submissions it starts took
  about 10%, about 30 µs each at 120-150 submissions per frame.
- **Open.**
  - VSYNC flips are not paced to vblank: `VideoOutSubmitFlip`
    (`VideoOut.cpp:2565`) validates `flip_mode` and never uses it, so
    titles that request VSYNC run uncapped. Pacing would cap them at the
    display rate.
  - Closed (2026-10-23): transient snapshots were indexed per command
    buffer, so each early submission re-captured them. See "Transient
    snapshots shared by a command pool's command buffers".
- **Verification.** 635 focused unit tests (state, packets, submission) and
  the graphics diagnostics integration test pass;
  `check_emulator_boundaries.py` passes.

## Per-draw shader resource scans memoized by layout and instruction class (2026-10-22)

- **Observed** (frame-pointer stack samples of the command-processor thread,
  robot platformer intro, Intel A770, warm caches, 12 s at 64 s):
  - `ShaderParseUsage2` held 32.5% of the thread. The sampled
    texture/sampler association took 38.6% of it, almost all in the
    copied-image descriptor flow, which re-ran a whole-program analysis on
    every draw although only the descriptor words change between draws.
  - Vertex programs carried no `ShaderCodeResourceMemo`, so their EUD
    descriptor-load and dynamic scalar-load scans ran uncached per draw.
  - The redefined and assembled buffer-descriptor scans, the scalar-buffer
    loop, the EUD span and the sampler mask each walked every instruction of
    the program per draw to reach a few buffer, sampler or descriptor loads.
    The zero-image check of each dynamically loaded S# did the same once per
    sampler load.
- **Change.**
  - The copied-image flow is split into a layout-only part and the
    value-dependent part. The program memo keeps the layout-only reads
    (consumer PC, texture descriptor, sampler index) per binding-layout
    signature, which lists every bind field that flow reads; at most 64
    layouts, cleared on overflow. Descriptor words are still applied per draw.
  - Vertex programs own two memos: one for the front-stage EUD code and one
    for the program code.
  - The memo keeps ascending instruction indices per class (buffer accesses,
    image-sampler users, 4- and 8-dword descriptor loads). The per-draw scans
    and the zero-image sampler check visit only those indices and keep their
    original checks. Pointer-table and fused-GS user-data descriptors pass
    their program's memo too.
  - The same index lists cover image reads, GDS or M0 writes and whether the
    program touches GDS memory. The GDS pointer source register is resolved
    once per draw instead of once per direct resource, and the zero-image
    check visits only image reads.
- **Measured** (same route, binary and window):
  - Memos bypassed by a temporary switch versus enabled: `ShaderParseUsage2`
    33.3% -> 22.3% of the thread, the association 14.1% -> 3.3%; 52-78 s
    window 400 -> 327 us/draw and 244 -> 209 us/dispatch; frame 1004 -> 1101
    at 100 s.
  - Instruction classes on top: `ShaderParseUsage2` 22.3% -> 17.8% of the
    thread; the redefined and assembled scans fell from 13.1% and 8.1% of it
    to 1.8% and 1.3%, and per-instruction vector-buffer classification left
    the samples.
  - The zero-image sampler check on top: `ShaderParseUsage2` 17.8% ->
    14.7% of the thread; the dynamic scalar-resource collection fell from
    29.7% to 15.7% of it. Per-window us/draw stays within scene variation
    (327-414 us at 33,000-48,000 draws per window).
  - GDS and image-read indices on top: `ShaderParseUsage2` 14.7% -> 10.4%
    of the thread (14 s at 72 s).
- **Verified.**
  - Unit suites `EmulatorGraphicsState*` (301), `EmulatorGraphicsPackets*`
    (284) and `EmulatorShader*` (316) pass; the graphics diagnostics
    integration test passes.
  - Strict sweep of the card title, roguelike platformer, racing title,
    preschool Unity title, insect platformer and fishing title (60-75 s
    each, before the zero-image change): no stop. The robot platformer's
    100 s runs pass frame 1,050 without a stop.
- **Open.** Every context switch of the thread sampled with its user stack
  (8 s at 58 s): blocked 74% of the window, on the CPU 26%. About 54% is
  spent in fence waits (rotating into a recording slot still in flight,
  `WAIT_REG_MEM` producers, indirect-dispatch and draw dependencies) and 20%
  idle waiting for guest submissions. Its next CPU costs:
  `PrepareStorageBuffers` 25% (transient snapshot compare and capture,
  `GpuMemoryCalcHash`).

## Host-only UCONFIG codes in indirect register blocks (2026-10-22)

- **Observed** (agent events of strict runs): the fishing title, the
  preschool Unity title and the racing title send indirect UCONFIG register
  blocks whose pairs 2 and 4 hold offset 0x80003FFD with value 0. That offset
  is not a hardware register. It is one of the host-only codes
  (0x80003FF4..0x80003FFF in `Pm4.h`) that the emulator's UC register-defaults
  tables hand to the guest, each with value 0. The guest copies the entry
  into its block unchanged. The command processor dropped those pairs with an
  `indirect_register_dropped` warning. Across about 400 recent runs this was
  the only dropped pair.
- **Change.** The indirect UCONFIG parser consumes a host-only code that
  holds its default value 0 without a state change, and stops on any other
  value, since no register models one.
- **Verified.** Strict 45 s runs of the fishing and preschool titles on the
  Intel host: no dropped pair, no stop.
- **Open.** Which hardware register, if any, the console library's defaults
  name for this entry.

## Depth array slices addressed and sampled as arrays (2026-10-22)

- **Observed** (bounded trace of the robot platformer):
  - Its shadow passes render a 1536x1536 16-bit depth target with
    `DB_DEPTH_VIEW` slices 0..0, 1..1 and 2..2. The depth and HTILE bases
    stay the same for every slice. Before them come three 0x30000-byte HTILE
    clears, at the HTILE base, +0x30000 and +0x60000. The next HTILE the
    guest allocates starts three strides after the base.
  - The shadow lookup samples a three-layer 2D-array T# at the depth base.
  - A second pool of 32-bit float depth is sampled as a 16-layer array. The
    title renders only some of its layers.
  - At boot the guest declares a 2048x2048 depth target over memory that
    still holds two of the 1536x1536 slices.
  - The renderer ignored the slice, which caused three faults:
    - every cascade rendered into one image;
    - the HTILE clears of slices 1 and 2 matched no target;
    - the sampled array view had one layer, so every cascade read the one
      rendered last.
- **Contract.**
  - The DB finds slice N of each plane (depth, stencil, HTILE) at the plane's
    base plus N times its slice size. For a single-level surface that slice
    size is the plane size the renderer already computes. The guest's HTILE
    clear stride (0x30000 for 1536x1536) matches it.
  - A sampled array layer reads the memory of that layer. A layer that no
    slice rendered holds what guest memory holds.
- **Change.**
  - `DescribeRenderDepthInfo` offsets the three plane bases by the slice.
    Each slice becomes its own depth image and takes its own HTILE clears.
  - Each of the following stops with a message: layered rendering (a slice
    range), slices on the previous generation, and slices of a mipmapped
    depth target.
  - A sampled depth array with several layers reads an array image owned by
    its first slice. A layer is copied from its slice's image when the slice
    was bound or written after its last copy. Depth binds, compute depth fills
    and storage-plane store-backs stamp the image's content.
  - A layer without a slice image is detiled from guest memory into the
    array. It is read only when the view and the range pass the checks of
    the guest-memory depth sample path: a 64 KiB tiled view with one level,
    no MSAA and no metadata (HTILE would change what the bytes mean),
    physical mapping, and no overlapping object that holds newer bytes. It is read again after a CPU write to its
    pages, and at every bind when those pages are not write-tracked. The
    staging buffer belongs to the recording and is freed when its command
    buffer is next used.
  - Each of the following stops with a message: a slice image that was never
    rendered, slices that differ from the first, a layer whose guest bytes
    another object owns, and a nonzero base array.
  - A depth target declared over another depth target's memory reclaims it,
    whatever the bases. Before, only a target at the same base did. The guest
    reuses array memory for targets of another extent.
- **Verified.** Strict runs on the Intel host (console warnings,
  7 GiB memory limit), and `EmulatorGraphicsState` (301 tests) passes.
  - Robot platformer: a 130 s run reaches frame 681 at about 20 fps with no
    stop. Before the guest-layer read, a longer run stopped at 143 s on an
    unrendered layer of the 16-layer pool. With it, runs of 190 s and 171 s
    pass that point with no stop. Under the 7 GiB limit they then stall near
    frame 850: the title peaks at 12.4 GiB, so the run is throttled while
    cold compute compiles run. A warm-cache run with a 14 GiB limit passes
    frame 1,400 with no stop and renders the space intro at 5-8 fps.
  - Sweep of the card title, the roguelike platformer, the racing title,
    the preschool Unity title, the insect platformer sequel and the fishing
    title: no stops. Frame counts stay within the spread between runs. The
    racing route ends in a race or in a menu depending on route timing,
    which also happened before this change.
- **Not verified.** The look of the shadow cascades in gameplay.

## Color CMASK fast clears and the eliminate pass (2026-10-22)

- **Observed** (bounded trace of the robot platformer):
  - Single-sample color targets with `CB_COLOR_INFO.FAST_CLEAR` set and no
    DCC have their CMASK filled with zero by the uniform compute fill. Their
    `CB_COLOR_CLEAR_WORD0/1` hold the clear color (for example the FP16 pair
    0.5, 0.5, 101.0, 0 on a 1024x1024 target).
  - Targets with DCC get CMASK 0xff and carry the clear in their DCC keys
    instead.
  - Draws with `CB_COLOR_CONTROL.MODE` 2 (eliminate fast clear, ROP3 0xcc)
    followed. They ran as ordinary draws, so the bound pixel shader's color
    landed on the target.
  - A target already materialized ignored the CMASK clear, so its previous
    contents showed through every pixel the following draws did not cover.
- **Contract.**
  - A CMASK nibble of 0 marks a fast-cleared 8x8 tile, which the color block
    reads as the clear words. A zero fill from the CMASK base that reaches
    every tile's nibble clears the surface.
  - The eliminate pass writes the clear words into the cleared tiles and
    discards the pixel shader's color.
  - Basis: the trace (zero CMASK only on fast-clear targets without DCC, the
    expanded value on DCC targets) and two independent implementations that
    agree on the zero code and on dropping the eliminate draw.
- **Change.**
  - The pending metadata-clear store, which already held DCC key fills,
    also serves CMASK. A single-level, single-slice, single-sample
    fast-clear target bound after a covering zero fill of its CMASK is
    cleared to its clear words.
  - A mode-2 draw binds each fast-clear or DCC target, which applies the
    pending CMASK or DCC clear, and records no draw. It refuses depth writes,
    which it does not model.
  - MSAA CMASK (FMASK compression states) is not decoded.
- **Verified.** Unit tests 2440/2440. In a strict 130-second run the robot
  platformer applied CMASK clears on seven targets (1024x1024 to 2432x1368)
  and the eliminate pass with no refusal, at an unchanged frame rate. A
  strict sweep (card title, roguelike platformer, racing title, preschool
  title, second insect platformer, fishing title; 60-75 s each) reached
  the same states with no stop and unchanged frame rates.

## Shader decoder refuses unimplemented encodings (2026-10-22)

- **Observed.** The Gen5 decoder turned unimplemented opcodes into `SBarrier`
  records ("treated as SBarrier (continuing)") and encodings used outside
  their generation into warnings. The translator emits nothing for such a
  record, so a shader that used one ran without that instruction's effect.
  This closes the placeholder debt recorded in `docs/bringup/history.md`.
- **Change.** Every unimplemented opcode stops translation with its
  instruction name, and so does an encoding used outside its generation. No
  placeholder record remains.
- **Verified.**
  - A temporary census decoded every opcode value of each encoding: 959
    decode and 4879 stop by name.
  - Strict sweep on the final binary (Intel Arc A770, 60 s per title,
    130 s for the robot platformer): the card title, the roguelike
    platformer, the fishing title, the racing title, the preschool title,
    both insect platformers, the sandbox title, the watercolor platformer
    and the isometric action title reach the same states as before, and
    none stops on a refused encoding.

## Output modifiers on vector results (2026-10-22)

- **Observed.** The robot platformer runs `v_cvt_f32_u32` with OMOD `mul:2`
  and `div:2`. The translator ignored OMOD and CLAMP on every conversion and
  integer emitter, so those results were off by a factor of two.
- **Rules** (RDNA2 ISA 6.2 and 6.5): OMOD scales floating-point results only.
  It is ignored for integer and bit results, in IEEE mode, and when output
  denormals are enabled. CLAMP saturates integer results and clamps float
  results to [0, 1]; on float-to-integer conversions it only enables the
  inexact exception.
- **Change.**
  - Conversions to f32 (`v_cvt_f32_*`, `v_cvt_off_f32_i4`, `v_cvt_f32_f64`)
    apply OMOD and CLAMP through the shared helpers.
  - Integer and bit emitters drop the OMOD warning and refuse CLAMP, whose
    saturation is not translated.
  - Half- and double-precision results refuse CLAMP, and refuse OMOD when the
    double/half denormal field (`FP_DENORM` bit 7) lets it take effect.
  - `v_cndmask_b32`, whose modifiers apply when the selected values are
    floats, refuses either modifier.
  - Float-to-integer conversions accept CLAMP as the exception switch it is.
- **Verified.** Translator version 150, geometry translator version 91.
  The robot platformer reaches its logo sequence (frame 347 at 130 s)
  with no output-modifier warning left in its log.

## Command processor cache events and acquires decoded generally (2026-10-22)

- **Observed** (bounded census of the CP packets five titles emit):
  - `EVENT_WRITE` `FLUSH_AND_INV_CB_PIXEL_DATA` (0x31) and
    `CACHE_FLUSH_AND_INV_EVENT` (0x16) with event index 0 as well as 7, and
    `DB_CACHE_FLUSH_AND_INV` (0x2a) with index 0 from the robot platformer.
  - `WRITE_DATA` with cache policy 3 from the watercolor platformer and the
    preschool title, and with dst 5 from the robot platformer.
  - `ACQUIRE_MEM` with ranged color and depth targets outside the old table
    of observed words (the robot platformer, the card title).
- **Change.**
  - `TriggerEvent` treats 0x16 and 0x31 at index 0 or 7, and 0x2a at
    index 0, as full barriers.
  - `WRITE_DATA` accepts every cache policy, and dst 5 as well as 4: dst
    bit 0 selects the PM4 engine (micro engine or prefetch parser) and
    bits 1-4 hold `DST_SEL`, so both are memory writes through L2. The
    software CP stores immediately, so neither the engine nor the GL2 policy
    hint has a visible effect. Basis: the PM4 field layout, independent
    implementations that agree on the dst encoding, and the title's writes
    landing on valid guest memory.
  - `ACQUIRE_MEM` decodes its size, base and target bits instead of matching
    whole words: no size or no target is a full barrier, a ranged color or
    depth target barriers the images in that range, and `TC_WB_ACTION_ENA`
    writes back.
- **Verified.** The general decode reproduces every case of the old table.
  On the final binary the robot platformer logs no `WRITE_DATA` warning,
  and no sweep title logs an event or acquire refusal.

## SW_64KB_R_X addressed by surface coordinates, 16-byte elements (2026-10-22)

- **Observed.** The robot platformer logged "unsupported SW_64KB_R_X element
  size": a 16-byte storage texture in the render-target swizzle fell through
  to the 8-byte equation, so texels overlapped.
- **Cause.** The 16-pipe `SW_64K_R_X` patterns of the published GFX10
  address library XOR x6 and y6 into bits 10 and 11. For 8-byte elements
  (128x64 block) y6 lies above the block; for 16-byte elements (64x64 block)
  x6 and y6 both do. The address library evaluates the pattern with surface
  coordinates, but `TileGetSw64kRxOffset` passed in-block coordinates, so
  every odd block row of an 8-byte surface had its 32-column strips swapped,
  and 16-byte elements had no equation.
- **Change.**
  - `Tile.cpp`: the pattern takes surface coordinates and gains the 16-byte
    equation (`x0 y0 x1 y1 | x3^y3 x4^y4 y5^x6 x5^y6 | y2 x2 y3 x4`). The
    1-, 2- and 4-byte equations mask their own bits and are unchanged.
  - `gen5_detile.comp` (and its generated include): the same coordinates in
    the detile and raw render scatter kernels.
  - `TileDetile.cpp`: the CPU detile accepts every 64 KiB element size.
  - `StorageTexture.cpp`: a render-target alias whose block sits on rows of
    opposite parity in the two images copies its 32-column strips swapped.
- **Verified.** Unit tests pin the published 16-byte pattern and the second
  block row of the 8-byte one; the existing alias test caught the strip
  swap. The robot platformer no longer logs the
  element-size warning.

## HLE trace lines formatted only when emitted (2026-10-22)

- **Symptom.** With console logging at the warning level, the card title
  ran gameplay at about 60 fps instead of 200-300 fps, and the roguelike
  platformer at about 75 fps.
- **Cause.** Every guest library call runs `PRINT_NAME()`
  (`Hle/Registration.h`, `Kernel/Trace.h`). The macro skipped silent
  output but, for console or file output, formatted the call time
  (`HH24:MI:SS.FFF`) before the level gate dropped the Info line. That
  formatting dominated the host profile. Silent runs never paid it, which
  is why wall-clock runs did not show the drop.
- **Change.** The macro checks the Info gate before it evaluates its
  arguments.
- **Verified** (Intel Arc A770, same scripted segment, frames counted at
  +26 s and +52 s):
  - Card title: about 70 fps before and 196 fps after with console logging
    at Warn; about 260 fps silent, unchanged.
  - Roguelike platformer: 71 fps before and 107 fps after with console
    logging; 92-113 fps silent. Its levels are generated per run, so
    single-run rates vary.
- **Open.**
  - The card title still runs about 25% slower with console logging than
    silent; the remaining cost was not attributed.
  - The roguelike platformer is bound by about 2.2 GPU fence waits per
    frame (1.1 ms each) with the command processor busy 77% of the time.

## Relocation protection round trips at module load (2026-10-22)

- **Observed.** A 150 s strict run of the preschool Unity title logged
  every guest protection change. About 572,000 changes of 8 bytes came
  during boot, two per relocated slot, from `PatchReplace`. It set the
  slot's page to read-write, wrote the slot and restored the old mode,
  even when the page was already writable.
- **Measured.** Timers around each relocation pass (Intel Arc A770, same
  title, 45 s run): 14 passes took 440 ms. 325 ms of it was inside
  `PatchReplace` for 286,201 slots, about 1.1 us each. The largest module
  patched 230,371 slots in 262 ms.
- **Change.** `PatchReplace` leaves a slot that already holds the value
  and writes a slot whose tracked protection allows writes directly.
  Read-only slots keep the protect, write and restore path. A direct
  write to a page under a GPU write lease faults into the existing lease
  handler, like other host writes into guest memory.
- **Verified.**
  - Same title, timers and run length: `PatchReplace` time fell from
    325 ms to about 12 ms (largest module 262 ms to 9.6 ms), and
    relocation as a whole from 440 ms to about 115 ms. The run reached
    the interactive phase with no stop.
  - 2440 unit tests pass. The boundary and graphics table gates pass.
  - The racing title, 75 s strict on the same binary: no stop, race
    reached at 52-80 FPS, clean capture.
- **Open.** The remaining 100 ms or so is spent outside `PatchReplace`
  (symbol lookup and relocation decoding) and was not profiled. Not
  measured on AMD.

## Depth-reference samples over a storage-detiled view (2026-10-22)

- **Symptom.** The racing title stopped now and then on
  `unsupported depth-reference image binding ... format=7 tile=24
  materialize=depth-unsupported ... 1x1 pitch=256 ... overlaps=2`
  (`GraphicsRenderBind.cpp`). It happened in 3 of 55 strict runs since
  2026-10-17. Two of them (2026-10-20, 2026-10-22) shared one overlap set:
  - a writable storage buffer containing the range (written by the GPU,
    write-back capable);
  - a texture equal to the range whose content origin was unknown.
- **Cause.**
  - A depth-reference sample whose range lies in a writable storage
    buffer becomes a texture detiled from that buffer (`depth-storage`).
  - That texture skips the guest upload. Since 2026-10-07, a texture
    that skips its guest upload records an unknown content origin.
  - When the same image was bound again while the texture still lived,
    the D16 source classifier counted it as a texture owner that held no
    CPU-uploaded bytes, and refused the bind.
  - The unit test for that case still modeled the texture as
    CPU-uploaded.
  - The only other way to get a texture that skips the upload is the
    tile-9/27 live-cover path, which never handles tile 24.
- **Change.**
  - Range provenance marks storage depth views: depth-view textures that
    skip the guest upload.
  - The classifier accepts them only while a writable storage buffer
    holds the range. That bind detiles the buffer into the view again.
  - Every other texture over the range still needs a CPU-uploaded origin.
  - The refusal message prints the flag for each overlapping object, so
    a recurrence shows whether a storage view was involved.
- **Verified.**
  - The unit test covers four cases: a storage view with its writable
    buffer is accepted; an unknown-origin texture without the flag, a
    storage view over read-only storage, and a lone storage view are all
    refused. Unit tests pass (2440).
  - A 120 s strict racing run on Intel A770 reached the race with correct
    visuals and about 58 fps, and did not stop.
  - The stop is too rare (about 1 in 25 runs) for one run to prove the
    fix.
- **Open.** The 2026-10-18 occurrence had a different overlap set: a
  texture containing the range, with an alias-invalidation origin, plus
  an equal CPU-uploaded texture. The classifier still refuses that case.
  Direction: decide whether an alias-invalidated texture that contains
  the range can still own content newer than guest memory.

## Shader translator: GDS writes in split and native compute waves (2026-10-22)

- **Regression.** A strict five-title Intel sweep after the paired
  removal stopped both insect platformers at 61 s on
  `shader emitter missing ... inst=DsWriteB32 [VaddrVdataOffsetGds]`.
- **Cause.** The runtime had already been choosing the split layout for
  wave64 compute (native when proven equivalent) before the removal. The
  GDS write lowering existed only in the paired bank emitter, which
  nothing selected any more. The stop therefore dates from the split
  default, not from the removal. Native equivalence still refuses GDS
  access, because GDS results depend on lane order, so these shaders run
  split.
- **Contract (RDNA2 ISA 3.6.1, 3.7, 10.4.3, 10.5).**
  - M0[15:0] is the size in bytes and M0[31:16] the base in bytes.
  - A store with ADDR + offset at or past the size is discarded.
  - A misaligned address is a memory violation.
- **Change.** Each invocation is one guest lane. It stores at
  M0.base + ADDR + offset when its EXEC bit is set, ADDR and
  ADDR + offset are below M0.size, the byte address is dword-aligned and
  the dword lies in the host GDS window. Any other store is dropped. The
  bounds are those of the removed paired emitter.
- **Verified.**
  - The GDS EXEC integration suite gained five write cases: base, size
    bound, single lane, misaligned base, and a split-wave64 high lane.
    They pass on Intel Arc A770 and on the AMD Raphael iGPU (RADV), both
    Mesa 26.2.5.
  - Unit tests pass (2440), the other shader integration suites pass,
    and the boundary and graphics-table gates pass.
  - Strict Intel runs: the void platformer ran 120 s and 200 s, and the
    sequel 120 s, with no stop. The void platformer reaches gameplay
    with a correct scene and HUD.
  - The first run after the fix compiled the new split modules cold and
    stayed black from about 79 s to past 105 s while loading. With warm
    caches, gameplay starts at about 105 s.
- **Open.**
  - Void platformer gameplay runs at about 68 fps (frames between agent
    samples), against about 81 fps on 89e3b892 (paired layout, many
    commits earlier). The route also reaches gameplay about 26 s later
    than on that build. Neither difference is attributed yet.

### Host driver: Mesa 26.2.5 RADV loses a narrowed EXEC

- **Seen** while building a write case whose M0 size bound dropped only
  lane 31 of a 32-lane wave.
- **What happened.**
  - NIR folded the constant bound into an inverse ballot of 0x7fffffff.
  - ACO emitted `s_bitset0_b32 vcc_lo, 31` on the `v_cmpx` mask, then
    copied the result into EXEC.
  - Post-RA copy elimination rewrote this as `s_bitset0_b32 exec_lo, 31`.
    `s_bitset0` also reads its destination, so the instruction now
    cleared the bit in the unnarrowed EXEC.
  - Lanes 0-30 all stored, instead of only the lanes `v_cmpx` selected.
- **Not a translator defect.** Adding any later read of the value hid
  the miscompile.
- **Integration suite.** The cases avoid this shape.
- **Production impact unknown.** A title is exposed only when a
  constant-folded mask has exactly one bit clear.

## Shader translator: paired wave64 layout removed (2026-10-22)

- **Why.** Compute Wave64 dispatch on 32-lane hosts builds only the
  split layout (each guest wave64 spans two 32-wide host subgroups, one
  guest lane per invocation) or the native layout. Nothing in the
  runtime selected the paired low/high bank layout any more; only tests
  built it.
- **Change.** The paired generator, its bank emitters, the paired
  fragment-compute backend, the paired admission analyses and their
  tests are removed. The instruction classifiers that native fragment
  proofs use are kept.
- **Verified.** Unit tests 2440 passed (23 skipped by design), the
  four shader and diagnostics integration suites passed on Intel Arc
  A770 (Mesa 26.2.5), and the boundary and graphics-table gates pass.
  Robot title, warm caches, strict, generic route, 150 s: no fatal stop,
  present 1374 at 137 s (1434 at 146 s before), longest hold after boot
  1.7 s.
- **One-time recompile.** Removing the enum value moved `Split64On32`
  from 2 to 1, and the strategy is part of the shader ID, so the 11 split
  modules met in that run got new keys and were translated and compiled
  again (11 SPIR-V compiles, 5.9 s in total, during boot). Their stored
  SPIR-V binaries are byte-identical to the entries stored under the old
  keys, so the GPU work is unchanged, and the old-key recipes still
  precompile to the same driver-cached pipelines (55 recipes, 49 ms).
- **Generator A/B.** A second robot run with the SPIR-V store set aside
  (Mesa cache warm) translated every module again: all 196 module entries
  it wrote (vertex, pixel, geometry and native and split compute) are
  byte-identical to the entries the previous translator stored under the
  same keys.

## Shader caches: whole-title SPIR-V store and versioned compute recipes (2026-10-22)

- **SPIR-V store.** Toolchain entries (`.spvbin`, keyed by the SPIR-V
  source) stored the full source text as identity, 0.3-2.9 MB each,
  against a 64 MiB store, a 16 MiB session write budget and eviction by
  write time. The robot title's store sat at 63 MiB, 82 % of it toolchain
  entries, and every run exhausted the budget (one run: 12 toolchain
  entries of 12 MiB and 35 modules of 3.7 MiB), so most translations were
  never persisted. The 128-bit source key is now the whole identity, the
  store is bounded at 1 GiB with a 256 MiB session budget, and its size is
  scanned once per session.
- **Compute recipes.** Recipes recorded by older translator versions were
  never invalidated (132 recipes, 34 MB). The two precompile workers start
  with the largest recipes, so they compiled stale 1.5-1.7 MB paired
  kernels for the whole session (minutes each, never finished), while the
  dispatching thread compiled the current kernels itself. A warm-run
  hold profiled at frame 872 showed both workers at 100 % in the driver.
  The recipe directory now carries the shader and geometry translator
  versions (`<title>-<version>-t<translator>-g<geometry>`), and starting
  the precompile removes the title's directories of other versions.
- **Measured** (Intel A770, Mesa 26.2.5, strict, robot title, generic
  route, 150 s, agent diagnostics at about 105 s). With the store fix
  only: 358 translation hits, 2 misses, two workers still on stale
  recipes, frame-time p99 2.57 s, longest `WAIT_REG_MEM` 1.25 s, longest
  flip wait 1.88 s, frame 1187 at 116 s. With both fixes, first run
  (recipes re-recorded): p99 0.38 s, longest `WAIT_REG_MEM` 22 ms, frame
  1415 at 137 s. Second run: 54 recipes compiled in the background (8.7 ms
  at most, driver cache hits), no translation miss, no SPIR-V compile, p99
  0.33 s, frame 1434 at 146 s; the longest hold (5.8 s) is the next level
  load, which the title itself reports as 4.1 s.
- **Open.** The Vulkan pipeline cache file (74 MB for this title) is
  rewritten whole at each checkpoint against a 128 MiB session budget, so
  one checkpoint per session fits; not shown to cost a warm run while the
  driver's own disk cache is enabled.
- **Working set (2026-11-15).** Store loads run on the ring thread, so a
  slow disk stalls rendering (1-2 s per read under a discard backlog in
  `PPSA21567 - Astro Bot`). The store now records each title's loaded
  entries in a manifest in its compute-recipe directory (this session's
  loads first, then carried names; rewritten only when the set changed),
  and the next
  session reads them into memory on a background thread (at most 4,096
  entries and 256 MiB, freed on use, validated like a file read). Evidence
  is in the robot platformer record "Freezes from the pipeline cache and
  array uploads (2026-11-15)".

## Shader translator: split geometry pass and compute row DPP (2026-10-22)

- **Geometry pass contract.** A merged ES+GS draw run as a compute pass
  now uses the split wave64 layout (`Split64On32`, required subgroup 32,
  one guest lane per invocation, workgroup of the guest subgroup's lanes).
  The paired geometry analysis, its classifier fallback to the compute
  classifier and its `+8` EUD rebase are removed: non-export instructions
  go through the split compute admission, exports and `GS_ALLOC_REQ`
  through the geometry classifier. The native exec init no longer writes
  the NGG `s3` prologue for geometry compute, whose own prologue sets it.
- **Row DPP in compute waves.** Row shifts, rotates and mirrors (DPP16
  controls 0x101-0x12f, 0x140, 0x141, full row and bank masks) were
  translated only in pixel shaders. A native wave32 compute wave and each
  half of a split wave64 hold whole 16-lane rows and no ghost lanes, so
  they now use the same per-row shuffle. The ISA DPP16 table states that
  BOUND_CTRL=1 writes zero for an out-of-row source and FI=0 reads zero
  from an inactive lane; the lowering substitutes exactly that zero, so
  BOUND_CTRL=1 shifts are admitted outside the proven fragment region.
  BOUND_CTRL=0 still needs the destination-preserving or/xor/add shape,
  and the proven fragment region, whose subgroup is narrower than the
  guest wave, still refuses BOUND_CTRL=1 shifts.
- **Verification.** Unit and shader integration suites pass; the robot
  platformer's logo stretch renders its particle dissolve (title record
  of the same date). The role-playing title's traveler map was blue
  before and after this change; the cause was the scalar-load base
  defect recorded in that title's file.

## Shader translator: float contraction and coherent loads (2026-10-22)

- **NoContraction on guest float adds and multiplies: no effect, not
  merged.** RDNA2 rounds `v_mul_f32` and `v_add_f32` separately, and SPIR-V
  lets a driver fuse an `OpFMul` that feeds an `OpFAdd` unless the result
  is decorated `NoContraction`. A translator change decorated every guest
  float add and multiply result. In the pixel path each guest result passes
  through a run-time `OpSelect` on the lane's EXEC bit, recomputed from the
  native ballot (quad broadcast plus helper invocation), so no guest
  multiply feeds a guest add directly and the driver cannot fuse the pair.
  No visible or measured change on Intel Arc A770. The change alters every
  shader hash, so it waits for a translator version bump that needs it.
- **Defect found, not fixed: GLC and DLC loads are not coherent.**
  `ShaderParseMUBUF.cpp:30` logs and ignores GLC on buffer loads, storage
  buffers are not decorated `Coherent` (only GDS is,
  `ShaderSpirvGenerator.cpp:1179`), and the translator emits no atomic
  loads. On RDNA2 a GLC=1 load misses L0 and reads L2, and DLC also misses
  L1: a kernel that polls a word another workgroup of the same dispatch
  publishes relies on this. Trigger: a cross-workgroup flag or counter
  poll; no title has been seen to need it. It does not explain the
  role-playing title's GPU hang, which stops in fixed-function state with
  the execution units idle. Direction: translate GLC or DLC word loads as
  device-scope atomic loads with acquire semantics.
  **Images since done (2026-11-28):** a GLC image load, load_mip, store or
  store_mip (RDNA2 8.1.10, the globally coherent policy) now parses into
  `mimg_coherent`, and the translator decorates every storage view of that
  shader `Coherent`; the views alias one binding, so the decoration is
  per shader, not per resource. Before, the parser stopped on it. GLC on a
  sample or gather still stops the run. Buffer loads are unchanged. Trigger:
  `PPSA38500 - Grand Theft Auto VI` while loading after the legal terms.
  Test: `GloballyCoherentLoadAndStoreDecorateTheStorageView`.
- **Defect found, not fixed: barriers in lane-conditional regions of the
  native wave64 route.** The native-equivalence proof refuses scalar
  memory side effects inside a region that `s_cbranch_execz` or
  `s_cbranch_vccz` can skip (`ShaderComputeWaveNativeEquivalence.cpp:960`),
  but `HasScalarSideEffect` (`:179`) does not include `s_barrier`. The
  native route needs no particular host subgroup size, so one guest
  wave64 can span several host subgroups, and each subgroup takes the skip
  from its own ballot. A host subgroup whose lanes are all inactive skips
  the region and its `OpControlBarrier` (`ShaderSpirvBuffer.cpp:3102`)
  while the rest of the guest wave executes it, which is undefined in
  Vulkan and can hang the GPU. On the guest the whole wave executes the
  barrier as long as any lane is active. Trigger: a barrier inside such a
  region whose condition differs between the 32-lane halves of a guest
  wave; no admitted kernel has been seen to do this. Direction: refuse
  `s_barrier` inside lane-conditional regions in the proof, or keep the
  skip off for regions that contain one.

## Depth sampling: integer reads and dropped pending clears (2026-10-22, found by inspection)

- **Defect found, not fixed: integer reads of a live depth target.** A
  Gen5 texture with tile mode 24 is looked up as a depth target whatever
  its format: `GraphicsRenderBind.cpp:3542` only logs a format other than
  22, and `:3680` then binds the depth target's depth view. For a regular
  sample the descriptor follows the guest format, so an unsigned-integer
  format lands in the integer sampled set (`:4435`) over a float depth
  view. Vulkan requires the view's numeric format to match the shader's
  sampled type (VUID-vkCmdDraw-format-07753), and the guest expects the
  raw depth bits. The depth-reference check (`:4270`) runs only for
  depth-reference and mixed sampling. Trigger: an integer T# over a depth
  target that is still live; no title has been seen to do this. Only 2 of
  1055 recorded run logs keep ignored-condition warnings, so their absence
  is not evidence. Direction: refuse an integer format over a depth
  target, or copy the depth bits into an integer image of the guest
  format.
- **Defect found, not fixed: pending depth clears are dropped.**
  `RetainPendingBounded` (`Objects/DepthMeta.cpp:43`) keeps at most 64
  pending HTILE clears, keyed by address, and erases the oldest when a
  65th address is cleared before any is consumed. The depth bind that
  should consume the erased clear then finds none
  (`GraphicsRenderAttachments.cpp:762`) and keeps the previous host depth.
  The stale-depth ghosts fixed on 2026-10-19 had this symptom from another
  cause. Trigger: more than 64 distinct depth metadata ranges cleared
  between their binds; not observed. Direction: stop with the pending
  count instead of dropping a clear, since the drop changes guest-visible
  depth.

## EXECZ skip over a join shared with an outer branch (2026-10-20)

- **Symptom.** The well platformer stopped at 77-122 s on the new-game
  route: a pixel shader (crc d0354e07) failed SPIR-V validation ("branches
  to the selection construct, but not to the selection header").
- **Shape.** A uniform `s_cbranch_scc0` at 0x38 targets 0x98. Its
  fallthrough masks EXEC, and `s_cbranch_execz` at 0x50 skips to 0xe0, past
  0x98. Rule 1 of `FindReconvergence` merges the uniform branch at 0x98, but
  the skip can bypass 0x98. Block 0x98 is shared by two regions that are
  not nested, so no structured selection expresses the program.
- **Fix.** A parse pass (`ShaderExecSkip.cpp`) removes an
  `s_cbranch_execz` when three conditions hold:
  - another branch, from outside the skipped range, lands inside it;
  - every instruction in the range only has EXEC-masked effects, or
    defines scalar words (no EXEC writes, no memory writes, no exports,
    no `v_writelane`);
  - none of those scalar words (including implicit SCC and VCC) is read
    on any path from the target before being redefined.

  Under these conditions, running the range with an empty EXEC leaves the
  same state as the skip. Here the range writes only `vcc`, which is dead
  after 0xe0. A nested skip, where nothing enters the range from outside,
  is kept, so empty waves still skip their work. The parser's fallthrough
  label for the removed branch is disabled with it. Translator version 141.
- **Tests.** One unit test reproduces the validator error without the
  pass and validates the SPIR-V with it. A second test keeps the skip when
  the target reads a scalar the range defines. The compute-wave equivalence
  and fragment mask-flow suites still pass (2480 tests).
- **Verified.** Intel Arc A770, Mesa ANV 26.2.5, new-game route. Before
  the fix the well platformer stopped at 85 s. A first version of the pass
  (without the entered-from-outside condition) ran 181 s and reached
  gameplay (frame 6827). The final version ran 101 s in the ten-title sweep
  without a stop, and all ten titles ended with status 1. A 180 s run of the
  final version passed the 122 s stop seen before and ended in gameplay
  (frame 6837, about 40 fps).

## Descriptor churn and frame hitches on Intel (2026-10-19)

- **Hosts and method.** Intel Arc A770, Mesa ANV 26.2.5, Xe kernel driver,
  strict runs of 150-200 s with agent perf snapshots every 30 s. Compare
  µs per draw per segment. Do not compare fps across segments with
  different content.
- **Descriptor churn (racing title, gameplay).**
  - About 40% of descriptor-set lookups miss, and the cache sits at its
    65536 live-set cap.
  - A miss usually differs from a cached set in one storage-buffer slot,
    or in the vertex-sharp uniform spill.
  - That spill is bound in about 35% of calls and nearly always misses,
    because it is uploaded into a new transient buffer on every draw.
  - About 30% of misses re-create a set the cap had evicted.
  - Cost per miss before the fix:

    | Step | Cost |
    | --- | --- |
    | Index the set | 1.4 µs |
    | Unindex an evicted set | 1.7 µs |
    | Trim batch | about 18 ms (about 1.2 µs per call, amortized) |
    | `vkUpdateDescriptorSets` | 0.37 µs |
    | Allocate | 0.25 µs |

- **Fix (d3206e17): positional reverse index.**
  - Each set records its position in every resource's reverse-index list,
    so unindexing swap-removes its entries in constant time.
  - Descriptor finalize per draw dropped from 5.6-7.0 µs to 4.0-4.7 µs in
    comparable racing segments.
  - Index and unindex left the top of the CP profile.
  - A 200 s fishing-title run with an invariant check on every index and
    unindex (temporary diagnostic) found no inconsistency.
  - The card title ran at 302-318 fps in two 150 s runs. These are single
    runs, not an attributed gain.
- **Earlier CP changes on this branch.**
  - Label holes in an ordered map, scanned from the first candidate (06d216af).
  - Table-driven instruction classifiers (d6a2cb42).
  - Together they removed about 11% of CP self time. In the heavy racing
    segment that is only about 1% of µs per draw.
- **Excluded: transient-pool affinity.** Reusing a transient snapshot from
  the same pool when its guest address repeats did not move the miss rate
  (40-50%). The guest rotates its constant-buffer addresses, so the keys
  differ anyway. Reverted.
- **Per-draw shader resource scans (fishing title, gameplay).**
  - In a 30 s user-space stack sample of the CP thread, scans of the shader
    instruction list on every draw took about 20%. The largest single cost
    was the EUD descriptor scan in the pixel path, about 5% with its
    classifiers. It walked every instruction, and walked back from every
    image consumer to its block start.
  - Excluded: memoizing the whole resource parse. A temporary counter over
    20,000-call windows saw about 55 programs but 12,000-14,000 distinct
    inputs (user SGPR values plus EUD table words). Even an ideal cache
    would hit at most about a third of calls.
  - Fix (a11c3ce9): the per-program resource memo records the code-only
    candidates once. These are the whole-descriptor S_LOADs at a constant
    offset, and the two S_LOAD_DWORDX4 halves of each split T#. Each draw
    applies only the pointer, entry-value and EUD span checks to them.
  - Equivalence: a temporary dual evaluation compared the old and new
    scans call by call. Results: fishing title 700,000 calls, role-playing
    title 80,000, puzzle title 32,000, robot platformer 40,000, unit suite.
    No mismatches. None of these titles reached a split T#, so new
    contract tests cover that path; a mutation check confirmed they fail
    without it.
  - Result: the scan dropped from about 3.6% to 0.3% of CP self time.
    Gameplay µs per draw went from 32.4-34.5 to 31.2-33.3, and p50 from
    42-43 ms to 41 ms. These are single runs with the sampler attached,
    within run-to-run noise.
  - Fix (c10b9cb4): the pixel path's device-address decision scanned every
    instruction three times per draw (about 2.5% of CP time). The immutable
    pixel analysis now lists the buffer, typed buffer and scalar loads, and
    each draw evaluates the same predicates on them only. A temporary
    old/new comparison over 4.85 million fishing-title draws found no
    mismatch; 3,027 of those draws needed the table.
  - Racing title after both fixes: 28.0-29.6 µs per draw in the late
    segments, against 30.6-32.4 in an earlier run of the same day. Single
    runs whose route phases differ, so this is indicative only. Captures
    show correct rendering.
  - Still per draw: redefined and assembled buffer descriptors (about
    1.5%), the EUD span scan (about 0.7%), and vertex-path scans without a
    memo.
  - Fix (93765196): texture binding read two diagnostic environment
    switches per bound texture; they are now read once per process.
    Environment reads were about 1.5% of CP time in total; the remaining
    ones are switches that tests set at runtime.
  - Fix (2026-10-23): with console logging at the Warn level, as in the
    sweep runs, every pipeline lookup still built the shader input-info
    dumps and every draw ran `hw_print`, because both checked only that
    logging was not silent; the level filter then dropped every line. In a
    CP-thread sample of the fishing title's dock they took about 2.5% of
    the thread (input-info dumps 1.8% with their level checks, `hw_print`
    0.6%). They now also require the Debug level, and a later sample of
    the same scene no longer shows them. Three more per-draw switches
    (`KYTY_DUMP_VIDEO_BIND`, `KYTY_DUMP_STORAGE_IMAGE`, `KYTY_DUMP_AA_REGS`)
    that no test sets are now read once per process too.
  - Excluded: caching the shared-backing population query that guest
    address preparation issues once per draw (one `fstat`, about 0.7%).
    It is the check that detects newly populated physical pages, so a
    cached value would miss them.
  - Always-on CP stage timers (`DebugStatsScopedTimer`, clock reads) cost
    about 6% of CP time. They feed the `kyty_agent` performance `_ns`
    fields, so making them opt-in is a contract change and is not done.
  - Fix (a0cf04b2): the elapsed-time statistics read `DebugStatsClock`
    instead of `steady_clock`. It reads the time-stamp counter (6.8 ns
    against 17.5 ns per read on the A770 host) and scales it to
    nanoseconds with a rate calibrated once against `steady_clock`. The
    `_ns` fields keep their unit. Hosts without an invariant counter, or
    whose kernel clock source is not the counter, keep `steady_clock`.
    A unit test checks the clock against `steady_clock` over 50 ms.
    Fishing title, warm caches, gameplay segments: p50 frame 38-39 ms to
    37 ms, 28.7-29.7 to 27.7-28.5 µs per draw, 670-693 to 695-716 flips
    per segment. Single runs; the gain is about 3%. A seven-title sweep
    on a0cf04b2 reached the same states as the previous sweep, with fps
    within run-to-run noise.
  - Fix: a disabled easy_profiler block still reads the clock twice for
    its frame counter (`[vdso]` and `profiler::Block` in the CP profile).
    Profiler blocks are now opened only when the configuration selects a
    profiler output. The draw and binding stage timers and the driver
    pipeline-cache save check use `DebugStatsClock`, and a clean pipeline
    cache skips its clock read. A unit test checks that blocks are
    recorded only when enabled. Fishing title, warm caches: 28.5-29.4 to
    27.2-28.1 µs per draw, CP time per flip 33-34.6 to 31.6-32.7 ms;
    single runs.
- **Frame hitches (fishing title, gameplay, steady segments).**
  - **One frame of about 120 ms per 30 s segment is the harness's native
    capture.** Its flip sequence equals the capture's frame number in every
    segment of two runs. It is not a runtime hitch. Do not count
    `frame_time_max_us` or `frames_over_100ms` in a segment that holds a
    capture.
  - **`vkQueueSubmit` sometimes takes 10-124 ms.**
    - Seen on the graphics and the utility queue alike, a few times per
      200 s run. A later 200 s run at 93765196 had none in its four
      gameplay segments: apart from the capture frame, no frame exceeded
      67 ms (p50 40 ms, p99 43-52 ms).
    - The queue mutex wait is 0. Thread CPU time equals wall time, and all
      of it is system time (`getrusage`).
    - The submit therefore spins in the kernel's exec path; it is not
      waiting on the GPU.
    - Kernel proactive compaction (`vm.compaction_proactiveness=20`) runs
      every 32 s. One pass migrated 5966 pages inside the same 0.5 s window
      as a 39 ms submit, while three other passes in that run caused no
      slow submit. In another run the slow-submit bursts were 31.8 s and
      64.7 s apart, one and two compaction periods. The trigger is likely,
      not proven.
    - Guest physical windows are imported as host pointers. Xe implements
      those as userptrs that it must revalidate after their pages move.
    - Importing the windows as dma-bufs (`udmabuf`, pinned pages; temporary
      diagnostic switch) removed every submit over 10 ms in one 200 s run.
      That run's steady p50 frame time was 46-47 ms, against 42-45 ms with
      host pointers. A second dma-buf run confirmed the cost: steady p50
      46-48 ms (about 21.3 fps) and 33.6-35.9 µs per draw, against 43 ms
      (about 23.5 fps) and 32.5-33.5 µs per draw in two host-pointer runs
      on the same warm caches. Pinned imports trade the rare stall for
      about 9% fps on every frame, so they are excluded as the default.
    - Not fixed. Direction: the host setting
      `vm.compaction_proactiveness=0`, which is the host owner's choice.
      An A/B with it is still needed to prove the trigger.
    - Two later 200 s runs on a quiet host (93765196) had no slow frame in
      gameplay apart from the capture frame. A 4 Hz poll of `/proc/vmstat`
      over the second run saw no compaction and no page migration at all
      (`compact_*`, `pgmigrate_success` unchanged). The stalls therefore
      need a fragmented host; a stall-free run without compaction is
      consistent with the trigger but does not prove it.
    - Owned snapshots of flexible memory are host-pointer imports too.
      They stayed host pointers in the dma-buf run, which had no slow
      submit, so whether they stall is untested.
  - **Excluded: uploads waiting behind graphics work.**
    - Small synchronous uploads (`UtilFillImage` and `UtilCopyBuffer` in
      `Utils.cpp`) took up to 176 ms.
    - The A770 family exposes one graphics queue, so the graphics, utility
      and present roles share one `VkQueue`.
    - The time was not the fence wait (0.1-3.7 ms). It was the submit
      described above.
  - **Still open.**
    - Pipeline misses of 50-180 ms with cold caches.
    - A run on warm caches still compiled 75 SPIR-V modules during
      loading. The route diverged in that run, so unstable cache keys are
      not established.
    - Area transitions take one 0.4-1.0 s frame.
    - Entering gameplay from the load (fishing title, warm caches, a0cf04b2)
      takes one frame of 0.1-0.9 s, different in each of four runs. In the
      0.9 s frame there was no pipeline miss and no SPIR-V compile, no
      wait above 50 ms, and no command-processor run above 42 ms. The delay
      is therefore upstream of the command processor: guest work, or a
      guest thread inside a runtime call or the host kernel. Two runs with
      a 100 ms poll of per-thread CPU and read calls (reads through the
      FUSE NTFS mount that holds the game files appear only in `rchar`)
      had no gameplay frame over 166 ms apart from frames next to the
      harness capture. The cause is open.
    - On cold caches, which the harness uses unless a run overrides them,
      entering gameplay compiles 16 pipelines in one 464 ms frame. The
      SPIR-V cache key includes the shader translator version, so every
      translator version change makes existing caches cold again.
- **Audio after the SDL 3 migration.** The playback stream is named after
  the executable instead of "SDL Application". A per-application mute that
  the session's audio policy had stored for that name silenced the
  harness's RMS tap. The SDL disk driver showed the emulator's output was
  audible. This is host state, not a code defect.
- **Defect seen once.** `DevToolsLifecycle.LiveStallCapturesOnceAndContinues`
  (`source/unit_test/src/devtools/UnitTestDevToolsLifecycle.cpp`) ran for
  more than 20 minutes at full CPU in one full-suite run, then passed in
  750 ms on the rerun. Direction: give the stall wait a bounded deadline
  and find the missed wake.
- **Fixed (ad8d4c76).**
  `EmulatorAudio.StandardSamplerRackDestroyWaitsForACallbackRunningOnAnotherThread`
  (`source/unit_test/src/emulator/UnitTestEmulatorAudio.cpp:8715`) hit its
  10 s barrier timeout in one full-suite run. The render thread did not
  miss the end callback: a rack destroy keeps one pin and waits for the
  other leases to go, but a lease release woke it only at zero pins, so a
  lookup released after the destroy began left it blocked. A release now
  wakes the destroy when at most its pin remains (`docs/AUDIO.md`: 24 of
  400 repeats failed before, 0 of 1,000 after). A test process that hung
  for hours at exit predates the fix; its core showed the main thread
  destroying a condition variable in `exit` while the blocked destroy still
  waited on it. On 2026-10-23 the test passed 15 of 15 runs on an idle host
  and 30 of 30 under a 12-core load.

## Open: WAIT_REG_MEM poll address 1 crashes the command processor (2026-10-17)

- Seen once in 11 strict Intel runs of the penitent platformer (new-game
  route), about 60 s in. The two runs after it on the same binary were clean.
- The CP thread faulted reading address `0x1` in
  `CommandProcessor::WaitRegMem32`
  (`source/emulator/src/Graphics/GraphicsRun.cpp`, first dereference of
  `*addr`). It was reached from `cp_op_wait_reg_mem_32` for a 7-dword
  `R_WAIT_MEM_32` packet (header `0xc0051028`).
- Neither emulator encoder can produce that address: both clear the low two
  bits (`GraphicsDcbWaitRegMem` and `GraphicsAgcWaitRegMemPatchAddress`). The
  packet was either encoded by the guest itself or read before the guest
  finished writing it.
- The existing guard only catches `nullptr`. Skipping the wait would hide the
  producer; the manual's rule ("prefer producers over symptoms") applies.
- Suggested direction: when the address is not a mapped guest page, stop with
  the packet dwords, the submission id and the command-buffer offset instead
  of faulting. Then use that context to find the producer: guest encoding, or
  a CP read that runs ahead of the guest write.

## Index snapshots over linked surfaces (2026-10-17)

- **Symptom.** After the device publication below, the sequel's next fence
  cost was the synchronous index upload. `update_func` → `UtilCopyBuffer`
  on the utility queue showed 23k waits and 6.5 s per ~80 s of play
  (symbolized fence stacks; `GraphicsRenderDrawIndex` →
  `GpuMemoryCreateObject` → IndexBuffer `create_func`).
- **Cause.** An indexed draw first tries a per-command-buffer snapshot of
  the index bytes (`TryUploadTransientReadOnlyBuffer`). The snapshot
  accepted only buffer overlaps. A refusal census (opt-in counter, one
  150 s run) showed that nearly every refused index range, all ≤ 4 KiB,
  lay inside a live surface:
  - Texture Contains: 36.7k.
  - RenderTexture Contains: 12.1k.
  - StorageTexture Contains: 2.5k.
  - Mixes of these with read-only buffers make up the rest.
  
  The refused range then became an IndexBuffer object, uploaded and waited
  on every time its guest bytes changed.
- **Why the snapshot is equivalent.** The create path links an IndexBuffer
  under these surfaces (`GpuMemoryAllowsIndexContainedInSurface`) and
  uploads it from guest memory. It is never seeded from the surface: render
  alias materialization applies only to incoming storage images, and the
  index object has no create-from-objects function. The snapshot copies
  the same guest bytes at the same bind point.
- **Change.** The index admission (renamed `IdleWritableStorage` →
  `IndexView`) also accepts the surfaces that rule links, with the same
  relations; a depth target qualifies only when crossed. Buffers keep their
  rules: read-only, or idle writable storage. Vertex and storage snapshots
  are unchanged.
- **Boot stall check (fishing title, 10 boots of 45 s on this build).**
  - 8 of 10 boots were clean.
  - The other 2 stopped at frame 3 with 2 presents. The `stall-diagnostics`
    counters showed 1 draw, 1 dispatch, no index binding
    (`draw_index_buffer_binding_ns` 0), 3 transient probes (all hits) and
    no device-address preparation.
  - The changed admission never ran before those stalls, so this frame-3
    boot stall is an independent, intermittent defect. It also weakens the
    attribution in "Index buffer objects through the mapping: excluded
    (2026-10-11)": that stall had the same signature.
  - It predates both of today's graphics changes. The run history holds the
    same stall on builds f91e7106 (2026-10-14) and 4175df97 (2026-10-16):
    6 of 85 recorded runs of the fishing title.
  - It is a hang, not a slow boot. In 200 s runs, status still read frame 3
    and 2 presents 168-204 s after the last present.
  - Open defect: the stall is at frame 3 with every guest thread waiting,
    and `sync-waits` is disabled by default.
  - Direction: enable sync-wait tracking and take host stacks of the
    command-processor thread at the stall. The 2026-10-11 record saw it
    runnable inside the driver's graphics pipeline creation.
  - 2026-10-23: the stall recurred once on an earlier build of the day.
    - In 2 of the 3 stall snapshots of 2026-10-22/23, an IL2CPP-started
      guest thread was inside emulator code (host return address, no
      recorded wait type). The third snapshot did not show it.
    - The next 28 boots in a row were clean (8 sweep boots, then 20
      boots stopped at 16 s once past frame 3), up to the build with the
      compute ring wrap fix. At the historical rate of about 7%, 28 clean
      boots make a remaining stall unlikely (about 13%) but do not show
      that it is gone.
    - It stays open. The next stall needs host stacks, not only agent
      snapshots.
  - Cause found later on 2026-10-23 from host stacks: a collector context
    request delivered under the virtual-memory lock. Fixed by "Collector
    context requests delivered only at safe points".
- **Evidence (Intel, strict, one run each, capture-method fps).** Every run
  ended in status 1 with no error, and the final captures show intact
  geometry.
  - Sequel, gameplay windows: 85.6/90.2 fps, against 73.0/77.9/73.2 on the
    previous build.
  - Sequel, perf snapshots: 8.1k-9.0k fence waits and 8.8-9.6 s per 26 s
    window, against 15k and 11.5-12.0 s.
  - Insect platformer: 115-127 fps in play, against 90-91.
  - Card title: 183-234 fps.
  - Fishing title: 21-22 fps, unchanged.
  - Beat 'em up: 14-17 fps, unchanged.
  - Sandbox title: same timeline as the previous build, about 12k frames,
    then the same late drop that main18 shows.
  - Emulator unit suite: 2245 passed, 9 skipped.

## Same-queue storage published on the device before guest-address reads (2026-10-17)

- **Symptom.** In the sequel's gameplay on Intel, about 46% of each 26 s
  window was spent in CPU fence waits (12.0-12.2 s, 21.8k-22.5k waits).
  Symbolized fence stacks (~80 s window) attributed them to:
  - `RetryGuestDeviceAddressDraw` (`GraphicsRun.cpp`): 12.4k waits, 16.9 s.
  - Synchronous create/update uploads through a temporary command buffer:
    23k waits, 6.5 s.
  - Present: 4.4k waits, 1.6 s.
  
  The GPU render engine was 42.9% busy (xe fdinfo cycles), so the frame is
  bound by CPU waits, not by the GPU.
- **Cause.** `PrepareGuestDeviceAddressForRead` refuses a draw while any
  writable storage in the registered device-address ranges has an incomplete
  use. The draw then waits for the CPU write-back. A census showed both the
  producer and the consumer of every such storage on queue 8, so the guest
  only needs device order, not a CPU round trip.
- **Change.** `PublishPendingStorageToGuestAddress`
  (`GraphicsRenderAttachments.cpp`) handles the case where every incomplete
  use is on the consumer's queue and `StorageIsWholeGuestContent` holds:
  - Conditions: one block, no linked objects, no depth metadata, hashed and
    page-fault tracked, no guest write since the last sync, and no label
    fence in the range.
  - It records a buffer-to-import copy between barriers in the consumer's
    command buffer and marks the object published by that submission.
  - The submission becomes a use of the object (`RecordUse`), so release and
    the completion write-back follow the copy.
  - That later write-back adopts the device result (page snapshot and
    write notification) without writing guest memory again
    (`StorageBufferWriteBackPublishedDevice`), so a CPU store made after the
    copy is not overwritten. The unit test
    `EmulatorLabelPublication.DevicePublishedWriteBackKeepsLaterCpuStores`
    covers this.
  - The rest keeps the CPU wait: any other queue, aliases or depth metadata.
- **Evidence (Intel, strict).** Frame rates use the main18 method: frames
  between two native captures divided by the seconds between them.
  - Sequel, A/B on one build. With the change: 67.6/76.8/71.5 fps. Without
    it: 58.7/71.5/65.2 fps. main18: 54.8/58.5/50.9 fps.
  - Sequel, perf snapshots per 26 s window. With the change: 15.1k/14.7k
    waits, 11.5-12.0 s. Without it: 22.5k/21.8k waits, 12.0-12.2 s.
  - Sequel, final build: 68.5-77.9 fps.
  - Card title: 181-210 fps.
  - Beat 'em up: 14-17 fps (main18 15-20).
  - Fishing title: 21-22 fps (main18 16-23).
  - Sandbox title: 49-79 fps, then 10 and 8 in the last windows. main18
    shows the same late drop: 64-66, then 37.5, 2.0, 0.6 and 6.6.
  - Insect platformer, first run: a strict stop at 182 s (see below).
  - Insect platformer, rerun on the same binary: passed 200 s at 90.0/91.3
    fps in play (main18: 62.9/53.4/50.7).
- **Not tested.**
  - AMD: the iGPU is wedged by gfx ring timeouts and needs a host reboot.
  - `scripts/kyty_playable_regression.py` was not run. The emulator unit
    suite (2245 passed, 9 skipped), `check_emulator_boundaries.py --strict`
    and `check_graphics_tables.py` were run.
- **No repeated copies.** `CollectWritableStorage` skips a storage that is
  already published on the consumer queue at its current `write_uses`. A
  later device-address draw in the same command buffer therefore neither
  copies again nor waits for the publishing submission.
- **Excluded or left open.**
  - The largest remaining refusal is a 32 KiB storage that is exactly the
    HTILE block of a live depth target. A compute clear rewrites it every
    frame. It is depth metadata, so its write-back keeps its side effects and
    it still waits. Do not widen the gate to it without a depth-metadata
    contract.
  - A 49 KiB storage contained in a storage image also still waits.
  - Which storages alias depends on where the guest allocator places them in
    each run, so the hot set and the gain vary between runs.
  - Next lever: the synchronous create/update uploads (6.5 s per 80 s).
- **Open defect: `Texture - Contains - StorageTexture` (insect platformer,
  1 of 2 runs).**
  - Stop at `GpuMemoryCreate.cpp:1545`, 182 s into play.
  - A new 256 KiB storage image (0x40000) lies inside a 2 MiB CPU-uploaded
    Texture that is in use, not read-only, written by the GPU, and has 272
    linked parents.
  - `create_texel_bits_seed` only considers `Equals` relations, and no
    single-parent rule covers `Contains` for this pair.
  - Not attributed. The change does not touch this create path directly,
    but it does change storage lifetimes and timing.
  - The rerun on the same binary passed. Earlier runs of this title never
    hit it: the main18 Intel and AMD sweeps and the AMD platformer rerun,
    200 s each.
  - A second occurrence, `Texture - Crosses - StorageTexture`: a 256 KiB
    storage image at 22 s, in a run with console logging (2026-10-17). The
    console output changed the timing. The same relation family appears at
    a different time, which points to allocation placement rather than one
    fixed scene.
  - Direction: decide from the guest's descriptors whether the storage image
    reinterprets the texture's bytes (seed from guest memory and link, as
    `GpuMemoryAllowsStorageTextureContainedInRenderTarget` does) or only
    reuses freed memory (reclaim).

## Review findings recorded for later (2026-10-17)

An automated review of the main-sync pull request raised these. Each was
checked against the code; none is hit by a title in the current strict runs.

- `NetSocketAbort` (`Network.cpp:2111`): an abort with flags 0 while another
  thread is blocked in a blocking recv or accept stops on
  `EXIT_NOT_IMPLEMENTED`. This is a deliberate refusal, not a fake success:
  a real abort must wake the blocked host call and make it return the abort
  error. Direction: wake it (for example `shutdown` of the host descriptor
  or a self-pipe in the wait), map the result to the guest's abort error
  from a trace, and keep the pending-abort flags refused until they are
  evidenced.
- NGS2 sampler append (`AudioNgs2.cpp:2097-2105`, `Ngs2AppendSamplerPieces`)
  is not transactional. When a later piece of a multi-piece APPEND is
  unreadable or reaches `kMaxStreamPieces`, the earlier pieces are already
  appended when the call returns `kNgs2InvalidControl`, so a retry would
  duplicate audio. Direction: decode every piece first and commit them with
  one sampler call that checks the length and piece limits for the whole
  set.
- NGS2 stream budget (`AudioNgs2.cpp:2088`): `Ngs2SampleBudgetFits` counts
  the frames already played in the front streaming block, because
  `Playback::DropPlayedFrames` only runs inside `AppendPiece`, after the
  check. A stream that reaches the per-voice cap could then stall even
  though most of its frames were consumed. Direction: release the played
  frames before the budget check. The card title's 330 s run stays far
  below the cap.

## Uncompressed standard 64 KiB mip chains (2026-10-16)

- Observed (Intel, strict, card title, `generic` route): cards, jokers, the deck and the blind chips
  showed a mosaic of their sprite atlas, and the title-screen logo showed small copies of itself
  among large displaced blocks. UI frames and text were correct.
- Evidence: the sample-bind catalog shows every sprite atlas as format 56, tile 9
  (`SW_64KB_S`), 8 levels (`last_level=7`), with non-power-of-two sizes such as 1420x3040 at pitch
  1536. Level 0 as uploaded to the host image held the smaller levels at its top and the full-size
  sprites shifted below. `TileGetTextureSize` sent tile-9 chains of uncompressed formats through
  the precomputed-table lookup. The table has no tile-9 entries, so the fallback logged
  `levels != 1` and sized one level at offset 0. The upload then detiled level 0 from the start of
  the allocation, where the chain keeps its mip tail and smaller levels.
- Change: a tile-9 texture with more than one level takes the standard 64 KiB mip layout for
  its size and its upload, whatever the format. Before, only block-compressed formats did. GFX10
  places thin 64 KiB levels by block size and element size alone. That layout already served the
  block-compressed and render-target chains. Single-level uncompressed textures keep the one-level
  path.
- Verified (Intel, strict, card title, 60 s): the uploaded joker atlas level 0 is a regular grid
  of 142x190 cards from the origin. The tutorial joker, the deck back, the blind chips and the
  button glyphs render correctly. The racing (200 s) and fishing (240 s) strict runs bind no tile-9
  texture with mips, reach their usual states, and render as before.

## Pixel ADD_TID spill slots across control flow (2026-10-16)

- Observed (Intel, strict, world-entry): in a newly created sandbox-title world, the run
  stopped at 285 s with `fragment wave transport is required by the pixel stage ... reason=memory
  write: helper lanes would be observable` at `pc=0xc78`, guest wave64, no 64-lane host subgroup.
- Offline evidence: the title's shipped pixel programs were parsed and analysed one by one with the
  production admission (178 programs longer than the stop pc). The stop is the forward terrain
  pixel shader. At `0xc78` it spills one VGPR with `DS_WRITE_ADDTID_B32` (M0 = 0) and reloads it
  about 2,000 instructions later. Between the store and the reload it has EXEC changes, joins, a
  loop back edge, and an M0 save/restore around an interpolation. The previous proof accepted only
  a spill interval with no join, no EXEC write and no M0 write. It also lost the launch-parameter
  origin of M0 at every label, so the restore before `V_INTERP` could not be proved.
- Contract: the host gives each invocation a private array and omits TID. That is exact when
  every ADD_TID access has an exact aligned M0 base and the planes are equal or at least 256 bytes apart
  inside the declared extra LDS. With no other LDS instruction, a lane then only reads dwords it
  alone stores, whatever EXEC, branches or loops come between. A lane that did not store reads
  undefined bytes both from guest LDS and from its private array. The proof is now a forward
  dataflow over basic blocks: scalar origins keep what every path agrees on, and the planes stored
  on every path are intersected at joins. Each reload needs a store to its plane on every path, and
  each interpolation (anywhere in the program) must see the launch-parameter M0. Widening EXEC
  between a store and its reload is therefore no longer refused. A branch over the stores, paths
  that disagree on M0, aliasing planes and mixed DS accesses still are. The dead-store rule (every
  store read later) is gone: an unread private slot is unobservable.
- The new rule accepts a superset of the old one (same checks, path-precise). Offline scan of the
  178 programs: 132 admitted before, 146 after, and no program lost.
- Run (Intel, strict, world-entry, 300 s, with the compare fix below): the world loaded and
  gameplay held with textured terrain; no shader refusal. That run reopened the earlier world, so
  the refused shader's draw was not reproduced live; the offline proof on the shipped program is
  the evidence for it. The run stopped at 285 s in the recipe-book search (see the IME entry).

## Compares that overwrite their own scalar source (2026-10-16)

- The same terrain shader then refused at `pc=0x2b30`: "scalar written under divergent control flow
  is read after the join". A VCC branch on `V_CMP_NEQ_F32 s[8:9], 0, s9`, a compare of a scalar
  number, was treated as lane divergent. The uniform-compare check read the taint of `s9` after
  the instruction had already written its destination pair, so it saw a mask instead of a number.
- Fix: the compare's uniformity is judged on its sources before its destination is written, like
  the existing snapshot of uniform words for scalar mask algebra.
- Offline scan after both fixes: 168 of 178 programs admitted, including every earlier one. Found,
  not fixed: four banner forward shaders still refuse with "scalar written under divergent control
  flow" (`pc` 0x330 to 0x3b0), and six volume-population pixel shaders write device memory under
  helper lanes. Neither has appeared in a run yet, and neither is analysed. One lead for the first:
  a divergent region counts every instruction between the branch and its target as written,
  including blocks that leave by `S_BRANCH` past the join, so path-precise region writes may admit
  more.

## IME panel text without an open panel (2026-10-16)

- Observed (Intel, strict, sandbox title): opening the inventory's recipe-book search during
  gameplay stopped the run with `can't resolve lazy PLT import: ieCNrVrzKd4[Ime_v1]`.
- The NID is `sceImeSetText` (hash of the name). It replaces the text of the IME panel that
  `sceImeOpen` starts and takes `(const char16_t* text, uint32_t length)`. Independent
  implementations agree that it returns `0x80BC0002` (not opened) when no panel is open. Kyty
  implements no `sceImeOpen` panel, and the title had made no unresolved `sceImeOpen` call before,
  so no panel is open. `sceImeSetText` now returns that error.
- Observed (Intel, strict, PPSA17221 - Minecraft, world-entry route, 2026-11-15): 12 s after the
  world loaded the run stopped with `can't resolve lazy PLT import: WLxUN2WMim8[Ime_v1]`; the
  previous run of the same route did not make the call. The NID is `sceImeSetCaret` (hash of the
  name, checked against the two NIDs above), which moves the caret of the same panel. Independent
  implementations agree that it returns `0x80BC0002` without an open panel, before checking its
  pointer. It now returns that error. The next run of the route reached the world and held 60 s;
  whether that run made the call is not known (console silent).

## Four-byte render-target micro tile (2026-10-16)

- Observed (Intel, strict, world-entry route): in sandbox-title gameplay, plants and leaves
  showed red and green blocky patches, and grass block sides had stray blue dots.
- The block atlas is a 2048x2048 four-level render target (tile mode 27, four bytes per texel). The
  guest draws only level 0 on the GPU and samples the whole chain; levels 1 to 3 come from guest
  CPU-written tiled bytes that the host detiles when it creates the target. A gated dump of every
  level, compared with a box downsample of the host-rendered level 0, showed that each 8x8 micro
  tile of levels 1 to 3 was permuted. Swapping x1 with y0 and x2 with y2 in the detile matched the
  guest content. Mean absolute error per channel, before and after: level 1 8.12 to 4.93, level 2
  10.21 to 2.98, level 3 25.12 to 0.45. Two dumps from separate runs agree. The level 1 residual
  sits in regions where the guest filter or animated tiles differ; rows without them match exactly,
  so the bits above the micro tile were already right.
- Contract: inside a 64 KiB block, the four-byte `SW_64KB_R_X` layout orders the micro tile
  `x0 x1 y0 y1 y2 x2` (offset bits 2 to 7). Bits 8 to 15 are unchanged. The previous equation used
  the depth (`Z_X`) order `x0 y0 x1 y1 x2 y2`. Round trips through the host's own detile hid the
  error, because the tests built their input with the same helper. The GPU detile shader and its
  inverse for raw aliases take the same order; the checked-in SPIR-V is regenerated.
- Consequence for depth and colour aliases: the four-byte render-target and depth layouts now
  differ in the micro tile. The raw texel copy of 2026-10-13 copies host texels at equal (x, y), so
  it is exact only between views in the same layout. A D32 depth target is therefore seeded only
  from a mode 24 storage view (and the reverse); render targets and mode 27 storage views no longer
  seed it. Defect found, not fixed: a depth target that reads a mode 27 target's bytes now starts
  without them. Suggested direction: copy through the buffer stage with a compute pass that applies
  the micro-tile permutation (`x' = x0 | y0<<1 | y2<<2`, `y' = x1 | y1<<1 | x2<<2` inside each 8x8
  tile) instead of refusing.
- Verified (Intel, strict, world-entry, 300 s): the run opened a newly created world and
  spawned by frame 3,457. Captures show grass sides, sea grass and sugar cane with correct textures
  and no red or green blocks. At 285 s it stopped on a pixel shader that writes memory under a
  64-lane wave (`fragment wave transport ... helper lanes would be observable`); that shader had
  not appeared in earlier runs on the previous world and is recorded separately. Unit tests: 1,449
  graphics tests, the graphics diagnostics integration test and the checked-in detile SPIR-V check.

## Unread vertex snapshot tails (2026-10-16)

- In the fishing title's dock gameplay, transient capture cost 5.26 us per draw, but the copy itself
  only 1.63 us. A temporary counter showed `Commit` taking about 1.2 us per capture. The tail clear
  zeroed about 47 KB per capture against 8 KB copied. Over 300,000 captures, the vertex tails added
  up to about 13.5 GB (about 97,000 vertex captures, about 139 KB each); index tails took about
  35 MB and storage tails about 80 MB. `Acquire` hands a small capture the smallest free entry that
  fits, so small vertex captures land in large entries whose mark sits high. The pool peaked at
  63.0 MB in 402 entries, at its 64 MiB cap.
- The clear exists for reads past the logical size (see "Transient tail clearing" below). Vertex
  input reads record `r` at `r * stride + offset`, for the attribute's format size, and the draw
  fetches only records `[first, records)`. When the draw's record range is known and fits the
  declared records, and every attribute ends within its stride, nothing reads past
  `records * stride`. Only about 0.8 % of vertex captures did not meet that condition, and their
  tails were already zero.
- Change: the vertex-input format table records the bytes one fetch reads, and
  `VulkanVertexInputBindingFetchEnd` gives the end of a binding's attributes within a record.
  `BindVertexBuffers` asks for a zero tail only when the record range is unknown or clamped, or an
  attribute reaches past its stride. Without that request, `Commit` leaves the tail and its mark as
  they are. A snapshot reused by a consumer that needs the zero tail clears it first. Uploads, zero
  carriers, index and storage captures keep clearing.
- An indexed draw's record range comes from scanning the guest indexes on the host. The GPU reads
  the same values only when the indexes are bound from a snapshot; an `IndexBuffer` object can
  hold GPU writes the scan did not see. The indexed draw therefore binds its indexes before its
  vertex buffers, and skips vertex tails only when the indexes were snapshotted. The
  depth/stencil copy path always keeps the clear. Linear draws use the packet's vertex count, and
  indirect draws read their arguments after the pending write-backs, so their ranges are exact.
- Measured (Intel, strict, 240 s, dock route), against the same tree without the change:
  - transient capture: 5.26 to 2.70 us/draw;
  - command processing: 38.7 to 39.0 to 36.0 to 36.3 us/draw in steady windows;
  - draws per window: about 610,000 to about 650,000.

  The dock captures show the same scene. Live StorageBuffers ranged from 711 to 3,058, against 247
  to 406 in the comparison run. Two runs of the unchanged tree with timing counters also ranged
  from 357 to 2,316, so this count varies between runs and is not attributed to the change.
- Sandbox title (Intel, strict, 300 s, same route), against the index-snapshot run above:
  - transient capture: 1.54 to 1.43 and 1.45 us/draw;
  - command processing: 35.8 and 36.7 to 33.4 and 33.6 us/draw;
  - frame rate: 6.18 to 6.26 fps.

  Captures 30 s and 45 s after the spawn show textured terrain, trees and the HUD. The dark patch
  seen in late frames predates the change (see "Sandbox title: drifting dark patch on terrain").
- Racing title (Intel, strict, 200 s, `formula-drive`), with the indexed-draw rule above: command
  processing stayed at 43.3 to 45.2 us/draw in the race (42.7 to 44.8 before), and the street
  captures render lanes and tyre marks as before. The run stopped at 197 s on the open,
  intermittent depth-reference refusal recorded on 2026-10-11, outside the vertex path.

## Index snapshots over idle writable storage (2026-10-16)

- In the sandbox title's gameplay, index binding cost 5.2 us of about 29 us of command processing per
  draw outside fence waits. A temporary per-reason counter showed that 199,9xx of every 200,000
  index binds refused the transient snapshot and created an `IndexBuffer` object instead, at 3.6 to
  6.6 us each. Indexes averaged about 3 KB, over about 2,200 distinct addresses. Every refusal came
  from a writable StorageBuffer overlap. For the same ranges, `GpuMemoryAcquireGdsSource` always
  reported `GuestBytesCurrent`: no unpublished GPU write covered them.
- Change: the snapshot API takes an admission (`GpuMemorySnapshotAdmission`). The index-buffer
  capture asks for `IdleWritableStorage`. It also accepts writable StorageBuffer overlaps when no
  overlapping StorageBuffer is still `in_use` with GPU writes. That state is read at validation time
  from the object blocks, not from the cached overlap snapshot, and only after the read-only
  classification alone has refused the range. Every other snapshot consumer keeps the strict
  read-only admission.
- Broad variant, excluded: the same idle rule applied to every snapshot consumer (vertex, read-only
  storage views, storage-seed and gate captures). It reproduced the 2026-10-15 regression below.
  - Gameplay ran at 1.67 fps.
  - There were 114,036 live StorageBuffers (91,247 newly linked, 76,944 with truncated link
    traversal).
  - Transient validation took 14 s per 26 s window.

  Evaluating the write-back state at validation time does not prevent that regression, so its
  trigger lies in the non-index consumers.
- Measured (Intel, strict, 240 s, same route, gameplay window), against 4175df97:
  - index binding: 5.23 to 1.17 us/draw; no `IndexBuffer` objects are created;
  - command processing: 42.0 to 35.8 and 36.7 us/draw, of which fence waits 13.1 to 8.7 and 9.8;
  - frame rate: 5.57 to 6.66 and 6.54 fps; draws per window: 566k to 650k and 637k;
  - storage objects: 45 live StorageBuffers.

  A native capture 45 s after the spawn shows textured terrain, trees and the HUD; the one at 30 s
  caught the sky-only frames while the first chunks appear.
- Fishing title (Intel, strict, 240 s, dock route), which also covers 4175df97. Command processing
  ran at 38.7 to 40.2 us/draw in steady windows, against 39.7 to 41.1 on 88a1c297. Index binding stayed
  at 1.1 to 1.3 us/draw: its indexes were already snapshotted. The dock captures render as before.
  The first attempt hit the known intermittent boot stall at frame 3, which also reproduced on
  aa09403c that morning; the repeat ran clean.

## Materialization-cache clean ranges per draw (2026-10-16)

- `GpuMemory::ResetHash` took 5.0 % self time of the sandbox title's command-processor thread in
  gameplay. Each draw invalidates its colour targets and its depth ranges (depth, stencil and HTILE)
  in the materialization cache. A range invalidated before replays only the stores made since then;
  any other range scans all 2,048 slots. The cache remembered 4 clean ranges in FIFO order, so a draw
  with more than 4 attachment ranges cycled through them and each invalidation scanned every slot.
- Fix: remember 16 clean ranges.
- Measured (Intel, strict, 240 s, temporary counters): over the whole gameplay span, about 98.1 % of
  invalidations replay recent stores and 1.9 % scan every slot (98.7 % replay over the last ~600k
  invalidations); 0.05 % overflow the 256-store log. `ResetHash` fell out of the profile's top
  entries (below 1.2 %). Gameplay command processing went from 38.1 to 42.0 us/draw, with fence waits
  from 8.3 to 13.1 us/draw: without the waits, about 29.8 to 28.9 us/draw. The scenes differ between
  runs (619k against 566k draws per window), so the gain is within noise at window level.

## Descriptor-set recycling and deferred-release drain in dense gameplay (2026-10-16)

- Sandbox title gameplay is bound by the command processor. About 4,300 draws per frame, the thread is
  about 62 % running and about 28 % in GPU fence waits (kernel wait-channel sampling). A user-space
  profile of that thread put 18 % in the driver under `DescriptorCache::Allocate` and 11 % under
  `DescriptorCache::Free`, plus 4 % self time in `GpuDeferredDeletionQueue::DrainReady`.
- Temporary counters over 200,000 set requests showed:
  - 54,000 recycled hits;
  - 146,000 `vkAllocateDescriptorSets` calls;
  - 78,000 `vkFreeDescriptorSets` calls, every one because the recycle list was full;
  - no free of an untracked or in-flight set.

  About 61,000 live sets sat near `LIVE_SETS_MAX`. Each `TrimSets` retires 8,192 sets at once, which
  overflowed the 8,192-set recycle limit. The overflow went back to the driver, and the next sets of
  the same layouts had to be allocated again from pools whose free lists had grown long.
- Changes:
  - The recycle limit is now four trim batches (`RECYCLED_SETS_MAX`, 32,768). Pools never give memory
    back to the system, so holding a set only reserves pool space.
    (2026-10-28: the live-set cap is 16,384 and a trim retires 2,048 sets, so the limit is 8,192; see
    `PPSA21567 - ASTRO BOT` in `docs/titles/robot-platformer.md`.)
  - A full recycle list frees its oldest set, not the incoming one. With the incoming set freed, sets
    of layouts no longer in use stayed in the list until it was full of them, and driver frees per
    200,000 requests rose over the session from 3,400 to 29,000. Released sets are kept in release
    order with per-layout positions, so a layout still takes its newest set and eviction is constant
    time.
  - The deferred-release queue pops from a `std::deque`. Popping each ready entry from the front of a
    vector was quadratic when a trim enqueued 8,192 releases.
- Verified (Intel, strict, warm cache, same route):
  - With the larger limit alone, recycled hits rose to 53--85 % of set requests, and driver frees fell
    from 78,000 to 3,400 per 200,000 requests at first, rising to 29,000 as stale layouts filled the
    list. With oldest-first eviction, a 300 s run measured 53 % and then 98.5 % recycled hits,
    2,400 and 4,100 frees per 200,000 requests, and 25,000--30,000 sets held, below the limit.
  - Neither descriptor function nor `DrainReady` appears in the profile's top entries any more.
  - In the comparable gameplay window, resource binding fell from 23.9 to 15.0 us/draw and command
    processing from 52 to 40 us/draw, with 593k draws against 462k.
  - Regression check: the racing title (200 s) ends on its usual time-over screen. Its race windows
    improved too: resource binding fell from 20.5--20.9 to 16.0--16.5 us/draw, and command processing
    from 47--49 to 43--45 us/draw.
  - After the eviction change, the sandbox title's steady gameplay windows measured resource binding at
    11.6--11.7 us/draw and command processing at 33.9--34.4 us/draw, with 690k--700k draws per window.
  - Verified on Intel only. ANV ignores the pool `maxSets`; RADV enforces it, so the held sets there
    need about 64 more 512-set pools.
- Excluded:
  - Deferring the release of in-flight sets: the counters showed none, so that change was dropped.
- Regression check after the eviction change (Intel, strict, built from the 88a1c297 tree, 240 s): the
  fishing title docks and renders the harbor correctly. Its steady windows measured command processing
  at 39.7--41.1 us/draw (47.9--49.6 in the previous run), resource binding at 17.4--18.2 (27.0--28.1),
  and 19.6--19.9 fps (12.6--16.8).
- Open: the sandbox frame is still bound by command processing (about 34 us/draw) and GPU fence waits
  (about 5 s per 26-second window). Removing every fence wait would leave about 27 us/draw, so per-draw
  CPU cost stays the larger lever. The next profile entries are read-only snapshot comparison,
  `ResetHash`, timer reads, allocation, and per-draw shader re-analysis.
- Fence-wait attribution in sandbox gameplay (temporary per-call-site counters):
  - The longest waits come from indexed and auto-index draws whose shaders read guest memory through
    device addresses. Before such a draw, `GuestDeviceAddressPendingWriteBack` finds a writable storage
    buffer in a registered range with an incomplete use, waits for that submission, and writes the
    buffer back to guest memory.
  - The waited submissions belong to the compute ring (queue 8). The buffers are 48 B to 30 KiB, each
    with one recorded use and a write count that grows by about one per dispatch. Waits of 1 ms or more
    took a median of 2.1 ms (90th percentile 8.7 ms), three to four per frame. These per-wait details
    were sampled during world loading; the aggregate counters kept the same rate of slow waits through
    gameplay, but the waited objects were not sampled there.
  - By code reading, the compute ring already submits at the end of every ring run, so these waits are
    probably for compute work that is submitted and still running. The dependency state at the wait
    was not measured.
  - Excluded:
    - Snapshot refresh of tracked flexible-memory chunks, and the retired-table budget: 0, 0 and 2
      events against about 55,000 write-back waits. Only one 32 KiB chunk is tracked.
    - Retries repeating draw preparation: 2 retries in 54,000 waits. Device-address preparation runs
      before descriptor binding.
    - Waiting on read-only uses: every waited buffer had pending writes and one recorded use.
  - Direction, taken 2026-10-30: copying the whole storage object into the guest window is not
    equivalent to skipping the wait, because a dispatch may write only part of the object. Storage in
    physical ranges is now bound directly to the imported window; see "Storage objects bound over
    imported guest pages".

## Vertex shader identity limited to attribute dwords the program loads (2026-10-16)

- After the transient-entry fix below, sandbox title gameplay still compiled 210--300 SPIR-V modules
  per 26-second window (about 10 s of compile time) with a warm cache, and the 512-entry graphics
  pipeline cache evicted 500--600 pipelines per window. Translation misses kept arriving with zero
  translation-cache evictions, so new shader keys were being created, not old ones lost.
- A temporary log of every translation-miss key showed that the seven busiest vertex programs differed
  only in raw attribute-table dwords (`fetch_attrib_data`), each taking hundreds of distinct values.
  In every case, the varying dword was a hole in the program's input semantics: for example, semantics
  0, 1, 3 and 5 declared, with dwords 2 and 4 varying. The guest disassembly of these programs loads
  exactly the declared dwords from the attribute-table register (for example, `s_load_dwordx2` at 0,
  `s_load_dword` at 12 and 20). The hole dwords hold unrelated memory that changes per draw. Kyty
  copied every dword up to the highest semantic into the shader identity and into the SPIR-V constants,
  so the same program was translated and compiled once per hole value.
- Change: the cached vertex-stream scan of each program now records which attribute-table dwords its
  scalar loads read (all dwords when an offset is not constant). Dwords the program never loads are
  cleared before the identity is built. Loaded dwords and the decoded per-semantic resources are
  unchanged, so code generation for every dword the program reads is unchanged.
- Verified (Intel, strict, same warm cache, 300 s, same route), comparing the gameplay windows before
  and after:

  | Metric | Before | After |
  | --- | --- | --- |
  | SPIR-V compiles per window | 185--297 | 0--1 |
  | Pipeline evictions per window | 494--596 | 0 |
  | Command processing (us/draw) | 87--112 | 36--38 |
  | Draws per window | 225k--286k | 630k--655k |
  | Frame rate | 2.9--4.0 fps | 5.7--6.5 fps |

  The world also appears sooner. The route's last input is at 139 s. Gameplay was first captured at
  about 157 s after the change, against 208 s before; the earlier run still showed its loading screen
  at 182 s. Captures are about 25 s apart, so the gain is 25--50 s. Gameplay captures show the same textured
  terrain, trees and HUD. Regression check: the racing title (200 s) matches its previous run window
  for window (command processing 47--65 us/draw, at most 110 live objects, 0--2 compiles) and ends on
  its usual time-over screen.
- Note: the local warm SPIR-V cache had filled to its 64 MiB store limit, mostly with per-hole
  variants. It should be regenerated after this change.

## Transient snapshot entry ceiling in dense passes (2026-10-16)

- Sandbox title gameplay slowed from about 3 fps to about 1 fps within two minutes. Live GPU objects grew
  from 2.9k to 78k, almost all new read-only `StorageBuffer` objects. Per-draw transient validation rose
  from 9 to 51 us, and command processing from 112 to 170 us per draw.
- A temporary census of each persistent fallback recorded the refusal reason and pool state. The new
  objects were 272- and 320-byte ring constants. The command-buffer pool had refused them because the
  storage usage had reached its 4,096-entry ceiling, while it held only 8.8 MB of its 63 MiB snapshot
  budget. A pass of about 3,300 draws needs more views than that. Each refused view became a persistent
  object. Frame-age retirement (120 frames, 4,096 visits every 30 frames) cannot drain those at 1--3 fps,
  so every later overlap query walked a larger set.
- Excluded:
  - unstable copies (a guest writer racing the capture; 0 observed);
  - unallocated ranges (0);
  - overlap refusals (about 470 for these sizes, mostly views contained in a compute-written storage
    buffer, correctly refused).
- Change: the per-usage entry ceiling is now 16,384 (`kGpuMemoryTransientBufferMaxEntriesPerUsage`). The
  total-entry ceiling stays at three usages' worth. The byte budget is unchanged. Vulkan memory is
  already suballocated from pool blocks, so the ceiling only bounds `VkBuffer` objects. Entries persist
  across resets of the same command buffer.
- Verified (Intel, strict, warm shader cache, 300 s, same route), comparing the last two 26-second windows
  before and after:

  | Metric | Before | After |
  | --- | --- | --- |
  | Live objects | 33k, then 78k | 3.6k, then 4.0k |
  | New storage objects | 29.5k, then 44.5k | 10, then 5 |
  | Validation (us/draw) | 9.4, then 51 | 1.8, then 1.8 |
  | Resource binding (us/draw) | 32, then 91 | 18, then 20 |
  | Command processing (us/draw) | 112, then 170 | 89, then 87 |
  | Draws per window | 227k, then 153k | 280k, then 286k |

  Gameplay terrain renders as before. The remaining gameplay cost was shader work: 210--240 SPIR-V
  compiles per window (about 9.5 s) even with a warm cache. The entry above resolves it. Regression check: the racing title (200 s)
  matches its previous run window for window (command processing 48--65 us/draw, at most 125 live
  objects) and ends on its usual time-over screen.
- Open defect, not fixed: small read-only persistent buffers still ratchet upward. The pressure trigger
  `kGpuMemoryBufferPressureRetireBytes` (256 MiB, `GpuMemory.h`) never fires for tens of thousands of
  sub-KiB objects. `GpuMemory::FrameDone` (`GpuMemoryWriteback.cpp`) ages by presented frames, so a slow
  title retires almost nothing. Suggested direction: add an object-count trigger next to the byte
  trigger. Any future pool refusal would show up here as a climbing `live_objects`.

## Service plugins identified by their declared module name (2026-10-16)

- The preschool Unity title crashed about one second into module start with a guest read of address 4.
  Its package ships the same network-service plugin twice, byte-identical, once under a file name with
  a " 1" suffix. Package discovery sorts that copy first, so it is the one kept. Kyty then called its
  `module_start` with no arguments, because the native start descriptor was keyed by file name. The
  plugin printed its "old version" error and then dereferenced the null descriptor. The guest's own
  disassembly shows the check: argument size at least 0x10, `size == 0x10`, `version == 0x200`, and the
  callback stored from offset 8.
- The player passes that same descriptor at each of its four module load sites, so the descriptor
  belongs to the module, not to a path. Service plugins are now identified by the module name their ELF
  declares (`DT_OS_MODULE_INFO`). A scan of all 196 package modules in the local library
  (`Media/Plugins`, `Media/Modules`, `sce_module`) compared the old file-name rule with the new
  declared-name rule. They disagree only on this title's suffixed copy, so every other title gets the
  same start arguments as before.
- Open defect, predating this change and affecting all six plugins: the player's own descriptor carries
  a real callback, but Kyty passes `callback = 0`. Kyty also starts package plugins before the player
  does. When the player later calls `sceKernelLoadStartModule`, it gets the existing handle from the
  `FindProgramByFile` early return in `KernelLoadStartModule` (`LibKernel.cpp`), so its descriptor never
  reaches `module_start`. Suggested direction: defer `module_start` of package plugins to the guest's
  load call, so the guest's own arguments are used. A null callback call on a network-service path
  would point here.
- Verified (Intel, 150 s, strict): the title passes module start and the menus, and reaches its first
  playable scene. Still open: in that scene, sprite edges show light-blue fringes and the characters look
  point-sampled at low resolution; the menu frames are clean.

## Image reads through an all-zero descriptor (2026-10-16)

- The card title stopped before its first frame on `shader emitter missing:
  ... sampled=0/0/0 inst=ImageSample ... s[0:7], s[8:11]`. A resource-fold
  capture of that pixel program shows its metadata declares a read-only
  image slot at user data 0 and a sampler at 8, and all twelve user SGPRs
  are zero at the draw. The type nibble of a zero T# is not an image, so
  nothing was bound and the emitter had no image to sample.
- Contract: the RDNA2 ISA states that a resource set to all zeros acts as an
  unbound texture or buffer and returns (0, 0, 0, 0).
- Change: the usage parse records a sample or load whose T# is still the
  shader's entry user SGPRs and all eight dwords are zero
  (`zero_image_resources`, part of the module key). The emitter stores zero
  in each DMASK component of such a read; the image destination guard
  applies EXEC as for any image result. Gather, resinfo and atomics through
  a zero T# keep refusing; stores are below.
- Stores (2026-11-28): an image store through a T# loaded from memory whose
  eight words are all zero is discarded, and the load writes zero. A buffer
  type does not qualify for a store. Record: `PPSA38500 - Grand Theft Auto
  VI`, compute `9be22ee5`.
- Verified on Intel: the card title passes the stop (120 s, generic route)
  and stops at the next one, `fragment wave transport is required by the
  pixel stage` (a wave64 pixel program writes a scalar under divergent
  control flow and reads it after the join; the host has no native 64-lane
  subgroup), open. Roguelike control unchanged (4 captures, time limit).
  Unit test `SamplesThroughUnboundDescriptorReturnZero` covers the parse,
  the emitted zero stores and a T# rewritten before the read.
- Named-DMASK sample formats leave `mimg_dmask` unset; the zero read uses
  the decoded destination size, which every MIMG format sets to the DMASK
  component count.

## Alpha-only stores to one-channel storage images (2026-10-16)

- The insect platformer stopped at boot on `swizzle is not supported:
  format=1 swizzle=0x800` (`StorageTexture.cpp`). The descriptor is an R8
  storage image with `DST_SEL = (0, 0, 0, R)`. The dispatch is a copy:
  `image_load v[0:3]` from a sampled texture, then `image_store v[0:3]`
  with `dmask 0xf` to the R8 image.
- Under the existing contract (shader component i goes to memory channel
  `DST_SEL[i]`), memory red receives component 3 and the constant selects
  store nothing. The store emitter now skips constant selects, and the
  descriptor gets an identity view when the stored components cover the
  view: all four distinct channels, or red alone on a one-channel format
  (`VulkanStorageHasSingleChannel`). A four-channel view with a constant
  select still refuses, because one memory channel would have no source.
- Verified on Intel (180 s, generic route): the title passes the copy and
  reaches its brightness calibration screen and runs to the limit. Its
  text draws as solid glyph blocks from the first capture (open visual
  defect). The run does not establish which image the copy fills, nor
  whether the blocks relate to the menu glyph investigation recorded
  below.

## Physical ranges withdrawn while device addresses are prepared (2026-10-16)

- A survey of the library on Intel (Arc A770, 120 s strict runs) stopped five
  titles on `guest memory device addressing is unavailable for a shader that
  dereferences guest pointers`: the dream platformer, the insect platformer,
  its sequel, the gothic action platformer and the first-person puzzle title.
  Each logged `guest import failed: ... has no direct memory` just before.
  Three of them reached their time limit on 2026-10-10/11; the failure is
  timing-dependent (one earlier insect-platformer run passed it).
- A temporary trace in `PhysicalMemory::ResolvePhysical` (not committed)
  showed the dream platformer's failing span covered exactly by one view with
  `unmap_pending=1`, not released and with no release pending. The guest was
  unmapping the range. Until the quiesced unmap transaction drops the range
  from the device-address registry, a preparation on the command-processor
  thread still saw its resident pages, the resolution refused the view and the
  whole preparation failed.
- Change: `KernelResolvePhysical` returns `KernelPhysicalResolution`.
  `Withdrawing` means one view holds the span and is being unmapped, or its
  physical range is released or pending release. The importer leaves such a
  span unimported, as the release path already states that a released range
  must not be imported again; its quiesced release removes the range. Any
  other refusal still stops the run.
- Verified on Intel, one 120 s run each with the generic or title routes: the
  dream platformer (in gameplay), the gothic platformer (intro cinematic)
  and the puzzle title run to the limit; the insect sequel reaches its
  "Act 1" card and then stops on a new
  `unknown relation: DepthStencilBuffer - Crosses - IndexBuffer` (a 12-byte
  index read inside a live 1920x1080 depth buffer), open; the insect
  platformer reaches its next refusal, the alpha-only R8 storage selector
  (`format=1 swizzle=0x800`), open. The roguelike control run is unchanged
  (4 captures, time limit).
- The kernel-process test for `sendmsg`/`recvmsg` still expected `ENOSYS`
  from before both calls were implemented; it now expects `EBADF` for an
  invalid descriptor.

## Read-only snapshots over written-back writable buffers (2026-10-15, excluded)

- Question: in the sandbox title's world, about half of the draw-time
  read-only buffer snapshots (`GpuMemory::CaptureSnapshotReadOnlyBuffer`) are
  refused. Is the refusal a broken contract, and does it cost frame time?
- Observation on HEAD (Intel, in world, 40 s window): 9.1 fps, 2,554 draws per
  present (36.6 us per draw), 3.2M probes, 46% accepted, validation 0.44 us
  per probe. A temporary, uncommitted per-reason counter showed:
  - every refusal comes from an overlap group that is not read-only;
  - a 1-in-16 sample of those found the writable object always quiescent
    (write-back capable, `in_use=0`);
  - zero truncated or overflowing groups, zero non-buffer groups, zero
    unstable copies.
  The overlap entry tests `read_only`, which `GpuMemoryMergeReadOnlyUse` leaves
  false after the write-back cleared `in_use`.
- Change tried: count a quiescent write-back-capable object as current guest
  memory, and invalidate the overlap-snapshot cache whenever an object enters
  or leaves the pending write-back index. A unit test covered the
  transitions.
- Result: a regression, so it was not committed.
  - In world: 1.4 fps instead of 9.1.
  - 20% of probes accepted, at 47 us of validation each.
  - 173,779 live StorageBuffers (165k newly linked, 139k with truncated link
    traversal). On HEAD there are 21.
  - The mechanism was not isolated. The cache invalidation on every in-use
    change turns each refusal into a full overlap query. Accepted snapshots
    also change when the writable buffer's write-back runs. Retrying the idea
    needs a design that keeps the cached snapshot static and evaluates the
    write-back state at validation time, measured on the same route.
- Storage binding is not the frame-time lever there. In the HEAD window:
  - storage descriptors 2.2 s and transient validation 1.4 s;
  - command processor 36.5 s;
  - pipeline setup 9.2 s, of which 6.1 s is first-visit SPIR-V compilation;
  - resource binding 8.9 s;
  - fence waits 8.8 s;
  - state setup 4.9 s.
- Also excluded with temporary counters:
  - page-granular write-back overwriting CPU-written bytes: 96k pages checked,
    0 CPU-written bytes, 0 overwrites;
  - snapshot copy instability: 0 unstable copies in 4.58M.
- Earlier "unstable" counts were `Capture` returning false, mostly this
  overlap refusal, not a racing CPU writer.
- Object retirement (`GpuMemory::FrameDone`, 120-frame age, one pass every 30
  frames, 4,096 slot visits): on HEAD the in-world population stays flat.
  - 21 StorageBuffers, 979 index buffers, 774 vertex buffers.
  - 994 creates against 1,382 frees in 40 s.
  - No object-count trigger is needed for this title. The 85k-173k live
    StorageBuffers seen earlier came only from the build above and from
    diagnostic builds.

## Save data directory search patterns (2026-10-15)

- Symptom: the sandbox title never listed a saved world. Every boot showed the
  first-run flow, and the PLAY screen listed no worlds.
- Evidence: the guest searches its save directories with the patterns
  `<prefix>%@P%` and `<prefix>%@O%` (strings in the executable). The
  search compared the pattern with each directory name literally, so nothing
  matched. Two independent secondary implementations agree that `%` matches any
  run of characters (including none) and `_` exactly one.
- Change: `SaveDataDirectoryNameMatches` in `SaveDataPaths` implements those
  two wildcards (other characters literal, case-sensitive) and the directory
  search uses it.
- Test: `EmulatorSaveData.MatchesDirectorySearchPatterns`.
- Verified live: with a saved world the title skips the first-run flow, the
  PLAY screen lists the world and it loads in about 60 s.

## Guest thread-pointer loads without the TLS handler lock (2026-10-15)

- Symptom: the sandbox title took 60-110 s from its "ready to play" screen to
  the first world frame (world on screen at 183-209 s on the seeded route).
- Attribution: a guest-IP stack sampler over the world-creation threads put
  42% of their samples at one address, the TLS handler page
  (`handler_vaddr`, image base + aligned image size + the 0x1000 exception
  handler page). Every guest `mov rax, fs:[0]` is patched by
  `LoaderPatchTlsFsBaseLoads` into a call to that page, which held
  `Jit::SafeCall`: a process-wide spinlock, a 2,688-byte XSAVE into a shared
  buffer, a switch to a shared host stack, then `RuntimeLinker::TlsGetAddr`
  with the linker mutex, the static-TLS mutex and a hash-map lookup by thread.
  Worker threads of the title read their thread pointer that way many times
  per job, so they serialized on that lock.
- Change: the handler page now starts with `Jit::TlsCachedCall`. It reads the
  guest thread pointer from a host `thread_local` slot through its
  `fs`-relative offset, returns it when the slot is filled, and keeps flags and
  every register but `rax`. An empty slot (the first load on a thread) jumps to
  `SafeCall`, now at `handler_vaddr + 0x40`, whose `TlsMainGetAddr` fills the
  slot. The slot never goes stale: the main TLS block of a thread is fixed for
  its lifetime and static TLS is not resized while guest threads run. Linux
  x86-64 only; other hosts keep `SafeCall` at the handler address.
- Test: `EmulatorLoaderTls*.CachedCallReturnsThreadPointerOrTakesMissPath`
  runs the stub in an executable page (hit returns the cached pointer with
  `rcx` and the carry flag preserved; an empty slot takes the miss path).
- A/B on the same seeded sandbox route (Intel A770, strict, 300 s): loading
  screen at 132 s and world on screen at 145 s, against 183-209 s before;
  the handler page no longer appears in the sampler. In-world rate is
  unchanged (about 8.4 FPS); the world is now bound by Kyty's graphics thread
  (SPIR-V optimization, allocation, descriptor cache, memory hashing).
- Regression runs (same routes and environments as the 2026-10-15 baselines):
  - Racing title (200 s, render-target scope): the route started the race one
    checkpoint earlier and ended in TIME OVER; 22.8-28.8 FPS against
    21.0-27.8 FPS of an earlier run that took the same route branch. The
    in-race window of the usual route branch was not covered.
  - Fishing title (240 s, RADV): open sea 7.6-9.0 FPS against 7.6-8.1, dock
    9.1-9.5 FPS; gameplay reached.
  - Beat 'em up (300 s): gameplay reached, 12.2-18.4 FPS against 10.7-12.1
    (this route varies by about 5 FPS between runs of one binary). Reaching
    gameplay later (after the intro cinematics) in the beat 'em up and fishing
    runs also happens with four older binaries: route variance, not this change.
- Leads not taken in this change (measure before acting): the module-relative
  `TlsGetAddr(module, offset)` path still takes the linker mutex and scans the
  programs; `mmap_in_guest_window` took 9-25% and
  `GpuDirtyPageTracker::VisitWritePages` 12% of the loading threads' samples.

## Conditional command-buffer branch (2026-10-14)

- The role-playing title and the mechanical-fist platformer stopped on the
  unresolved `sceAgcCbBranch` import (`w1KFAHVqpaU`). The earlier held candidate
  was a jump that ignored the compare and the not-taken target.
- Contracts used:
  - Argument order: the published `CommandBuffer::branch` signature (branch mode,
    compare function, 64-bit compare address, mask and reference, then cache
    policy, target and size of each buffer). Waits use the same
    `CompareFunction` type.
  - Packet: the published `COND_INDIRECT_BUFFER` layout (opcode 0x3F, 14 dwords;
    mode 1 if-then, 2 if-then-else; functions 0-6 as `WAIT_REG_MEM`).
- Change: `sceAgcCbBranch` and `sceAgcCbBranchGetSize` (56 bytes) build that
  packet. The command processor tells it from `INDIRECT_BUFFER` by length,
  evaluates the 64-bit compare and runs the selected buffer as a nested call.
  Before reading the word, any write to it still pending in a recorded or queued
  submission is published, so the compare observes stream order.
- Live argument trace (temporary, removed), role-playing title, 55 calls: all use
  mode 1, function 0, mask and reference 0, a 64 KiB-aligned then-target of
  77-4129 dwords and a null else-target. This is the guest's command-buffer
  segment chaining.
- Result: that title now runs its whole window. The route reaches the initial
  settings, title, New Game and traveler selection at 6-9 fps.
- Open on that title:
  - The deferred menu defect is unchanged: the title menu background is solid
    magenta and the traveler-selection scene is black (see "Role-playing title
    menu defect").
  - The stick pans the selection scene and Circle returns to the title menu,
    but Cross with the quill on a traveler does not select it, so gameplay is
    not reached.
  - Its frame time is dominated by GPU waits: about 126 s of fence waits and
    108 s of `WAIT_REG_MEM` in a 231 s window.
- The mechanical-fist platformer still faults first on its startup weak-pointer
  race (27 s, guest mutex at 0x58), before any branch is built.

## Command-processor per-draw costs: armed ranges and descriptor reuse (2026-10-14)

- Method: the same scripted route does not reach the same scene in the same
  frame. Over the same 12 s window of the racing title the draws per frame were
  419, 363 and 779 in three runs, so frame rates of single windows are not
  comparable. The figures below are command-processor time per draw from two
  agent perf snapshots around a stack-sampler window (Intel, release build,
  strict run, render-target scope, the racing route at 150 s).
- Racing title, us per draw:

  | Build | Command processor | Object creation | Texture descriptors | Descriptor finalize |
  | --- | --- | --- | --- | --- |
  | Before | 55.9 | 5.73 | 7.28 | 5.83 |
  | Prefix compare, cached switches, armed proof | 45.3 | 1.89 | 3.12 | 6.86 |
  | Plus descriptor reuse (two runs) | 49.7 / 45.0 | 2.11 / 2.03 | 3.59 / 3.58 | 4.56 / 5.00 |

- Armed proof: dirty-page `Rearm` walked every page of a bound range on every
  bind (8.3% of the thread). A registered range whose pages were all armed now
  records the total change count of its blocks and returns early while it is
  unchanged. Writes and fallbacks already advance the block count; authority
  changes (unmap, protect) now advance it before and after the page update.
  Unit tests: a proven range is protected again after a write, and an unmapped
  range is recaptured after a second rearm; both fail with the proof compare
  removed.
- Prefix compare and cached switches: instruction-name prefix tests compared
  through library calls for every instruction of every draw, and opt-in dump
  switches read the environment per draw. Both disappear from the profile.
- Descriptor reuse: with the cheaper bind path the driver's descriptor-set
  allocate and free calls rose to 5.3% and 3.0% of the thread. A released set
  whose recorded submissions all completed is now kept for the next set of the
  same layout (at most 8192); the caller rewrites every binding. A set released
  with a resource while one of its submissions is pending returns to its pool
  as before. The driver free call leaves the profile; allocation drops to 1.2%.
- Fishing title at the dock, same route, the last windows: before 82.7 / 78.6 /
  95.3 us per draw at 1067-1203 draws per frame and 111.6 us at 845; after
  67.9 / 65.3 / 81.2 us at 1099-1207 and 101.8 / 103.2 us at 837-844 (about
  11.6 against 10.6 FPS in the last window). The new build reached the dock
  sooner. Captures render the boat, water and HUD correctly.
- Open: one racing run of an earlier descriptor-reuse build, which also reused
  sets released with a resource whatever their pending submissions, stopped
  presenting after 78 s (55.9 FPS until then) with every thread idle, no error
  and no kernel GPU reset. Three later runs of that build and one of the final
  build did not reproduce it. Cause unknown; the final build only reuses sets
  whose submissions completed.
- Excluded: memoizing per-draw input analysis by a key of the draw's shader
  and register inputs. A counting diagnostic on the fishing route found the
  cumulative share of draws matching a recent key falling from 77% over the
  first 50000 draws (loading screens) to 6.0% over 1.8 million, with almost no
  new matches over the last 500000 (gameplay), so the memo would only add a
  compare.
- Transient snapshot index: each snapshot capture walked every transient entry
  of the command buffer for an earlier snapshot of the same range and usage
  (4.6% of the racing thread). Entries holding a valid snapshot are now kept in
  a map by range and usage, updated where a snapshot is stored or overwritten;
  reuse still requires a byte match with guest memory. The capture drops to
  1.5%. Racing title 43.2 us per draw in one window (45.0 before). Fishing title
  at the dock, 1157-1163 draws per frame: 52.6-54.4 us per draw against
  65.3-67.9 with the previous commit and 78.6-82.7 before this section, about
  15 FPS against 11; the dock capture renders correctly.
- Regression runs on `6caf6261`, scripted routes: the fishing title on AMD
  holds the dock at 9.1-9.2 FPS (7.3-7.7 FPS recorded before), 69-72 us per draw
  at 1161-1163 draws per frame, and its dock capture matches the Intel one; the
  robot platformer on Intel reaches the studio logo and the loading phase at
  the same frame counts as `2696e271` (1120 against 1091 and 1118 presents in
  200 s). Its black rectangle over the nebula fade-in is pre-existing (the
  `2696e271` capture at frame 928 shows it). One 4.5 s gap between presents in
  its loading phase made the agent report `stalled` once; presents resumed.
- Excluded for the racing title: `ResetHash` self time is the inlined
  materialization-cache `InvalidateRange` scan (the only loop before
  `GetHeapId` in its disassembly). Scanning only live slots showed no gain in
  one window of a different scene (its share 8.0% against 5.9%, at 550 against
  780 draws per frame, so the shares are not comparable; cache occupancy was not
  measured). Remembering recently scanned clean ranges, already excluded
  for the fishing title above, left it at 6.9%: a store overlapping the
  attachment, most likely the attachment's own materialization, clears the memo
  every draw. A spatial index of the spans is the remaining direction.
- Remaining ranked costs on the racing title after these changes: `ResetHash`
  5.9-8.0%, `steady_clock::now` 3.6-4.1% (debug
  statistics timers, about a hundred per draw), instruction-prefix scans still
  3.1% (per-draw shader scans in `ShaderGetInputInfoPS` and the compute path,
  which reparses per dispatch), `mem_alloc` 2.9%, `ShaderParseUsage2` 2.7%,
  `ShaderCollectDynamicScalarResources` 2.3%.

## Static pointer-table resource plans: no measured gain (2026-10-14, excluded)

- Change under test: `travel/static-resource-plans` (memoized pointer-table
  resource plans, `6f5c0e90`) merged with this branch at `4c54c61d`; baseline is
  the same tree without the plans. Release builds, strict runs, the same
  scripted route, the same warmed SPIR-V cache, fixed 1280x720 RenderTargets.
  The plans build passes 2425 unit tests (2419 plus its six plan tests).
- Fishing title, the same scripted dock route, Intel Arc A770, ABBA order over three
  processes per variant (200 s each, the last four capture intervals): the
  baseline averaged 10.20 / 10.57 / 10.50 FPS (10.42) and the plans 8.70 /
  10.47 / 10.00 FPS (9.72). Without the lowest plans run, 10.5 versus 10.2.
  AMD, one pair at the same route: 6.2 versus 7.0 FPS, inside the run-to-run
  spread. The racing title pair desynchronized its route (different scenes) and
  is not comparable.
- Conclusion: no measurable frame-rate benefit on either host; this agrees with
  the earlier pilot, whose own state-setup timers did not decrease. The branch
  is kept unmerged. Revisit only with a counter that shows plan invocations on
  a CP-bound workload.

## Font library: guest outline rasterization (2026-10-14)

- Observed: on the robot platformer's title screen the "NEW GAME" pill drew
  its text as solid squares.
- Cause: glyph rendering filled every glyph box with full coverage and
  reported synthetic metrics.
- Change (8630816f): fonts opened from guest memory decode their TrueType
  or CFF outlines with the public-domain `stb_truetype` header. Metrics,
  horizontal layout and coverage come from the face; missing glyphs,
  unsupported surfaces and unreadable fonts return the library error codes.
- Verified: Intel robot platformer title screen shows "NEW GAME 1" and
  "NEW GAME 2" as text. Unit tests: 2,419 pass.
- Open: system font sets are opened by type and carry no guest bytes, so
  their handles have no face. Their glyph queries report NO_SUPPORT_GLYPH and
  `FontGetHorizontalLayout` returns placeholder values (`LibFont.cpp:491`).
  `FontGetVerticalLayout` (`LibFont.cpp:519`) is synthetic for every font.
  Real values need the system font set's face, which would come from a
  user-provided font directory (never committed).

## Runtime-built typed buffer descriptors (2026-10-12)

- Cause of the AMD fishing-title device loss at about 182 s: one pixel
  shader builds a V# from `s_getpc` (base = program address + a constant
  offset, 64 records, a format word written by the shader) and reads it with
  `TBUFFER_LOAD_FORMAT_X ... idxen` (32_FLOAT). The Gen5 MTBUF lowering used
  the V#'s first dword, the low half of a code address, as the index into the
  storage-buffer descriptor array. RADV computes that descriptor address
  modulo 2^32, so the fetch lands on an arbitrary page in the descriptor
  window. When the page is unmapped, the kernel reports an `SQC (data)`
  fault. Guest addresses differ between runs, which explains why the loss is
  intermittent. The fault page and the set bases logged for the faulting
  pipeline give an index that matches a 256-aligned code base.
- Contract: a vector buffer load whose V# no discovered resource describes
  holds a guest base. That means no bound storage-buffer register and no
  mapped descriptor `S_LOAD` whose destination reaches this consumer. Such a
  load is read through guest device addressing
  (`ShaderVectorBufferUsesRuntimeDescriptor`). The MUBUF paths already did
  this; the five Gen5 MTBUF recompilers now do too, outside the vertex stage.
  The supported typed formats are unconverted 32-bit floats, so the dwords
  are read as stored. The instruction's format sizes the element for the
  range check ("the MTBUF derives the data format from the instruction").
  Pixel and compute shaders with such a load request the device-address
  table.
- Limit: vertex-stage MTBUF loads keep the stream resolver, which owns the
  fetched stream V#s. A vertex shader that builds a typed V# from `s_getpc`
  is still clamped to zero by that resolver.
- Excluded on the way:
  - The vertex shader of the faulting pipeline indexes the descriptor array
    only through metadata blocks 0 and 1. Its layout was stable for a whole
    200 s run.
  - The pixel shader's metadata blocks were always slots.
  - Transient V# uniform uploads: each entry is its own buffer, keyed by
    unique id plus range.
  - Buffer-object use after free, the guest device-address table and its
    imports, and image and sampler indices were all excluded. The fault also
    reproduced with serialized submits and RADV shader sync.
- Verified:
  - AMD Raphael (RADV), strict 200 s fishing-title runs:
    - A run with the final binary reached gameplay (mayor dialogue in the
      town) with no device loss, at 7.2-7.4 fps in the hold windows.
    - Two earlier runs with the same fix plus layout logging also kept the
      device; their fps (3.4-7.1) is not representative.
    - Before the fix, most baseline runs lost the device at 180-183 s. No
      baseline fps exists for the hold windows, so the AMD fps is a first
      measurement and not a comparison.
  - Intel Arc A770: a strict 200 s run reaches gameplay with no error, at
    10.3-10.9 fps in the hold windows. A baseline run on the same route
    measured 9.3-12.5 fps, so the difference is within the window spread.
    Draws that use this pixel shader now pay a guest write-back before the
    table is read. On Intel, this load used to read through an arbitrary
    descriptor, so capture differences in those draws are corrections.
  - Intel strict sweep (`Fixed` + RenderTargets): the watercolour
    platformer, the gothic action platformer, the ninja platformer, the
    isometric roguelike, the pixel exploration title, the artillery title,
    the roguelite action platformer and the racing title ended with status 1
    and the same capture counts as the previous binary, with coherent last
    captures. The racing title's window 4 ran at 96 fps against 84 fps
    before, which is within the spread between windows. The robot
    platformer still produces no capture on Intel, as before.
  - AMD strict sweep (`Fixed` + RenderTargets): the same eight titles ended
    with status 1 and the same capture counts. The racing title ran at
    24.5 fps against about 24 before. The robot platformer still stops at
    about 61 s on `!create_all_the_same`, as before.
  - Unit suites: 997 shader and graphics tests, including two new getpc
    typed-load cases. Gate scripts: boundaries, graphics tables.

## Command-processor costs after render pass continuation (2026-10-12)

Intel Arc A770, `Fixed` 1280x720 + RenderTargets, the Unity fishing title in
gameplay (about 1,160 draws per frame, 11.6 fps). A line-level CPU profile of
the command-processor thread over 15 s puts 6.7% on the span scan of
`GpuMemoryMaterializationCache::InvalidateRange` and 4.7% on the probe loop of
`GpuDirtyPageTracker::FindPage`. No other source line takes more than 2%.

- Excluded: long probe chains in the dirty-page table. Diagnostic counters
  on the same route measured 79-90 k live pages and 75-79 k tombstones in the
  262,144-slot table, with an average of 1.3 probe steps per lookup and 2.6-3.3
  per miss. The cost is volume instead. Each `Rearm` performs about 400 page
  lookups, and `GpuMemory::Update` re-arms every bound object once per guest
  command batch, which gets a new submit id. The title submits about 78
  batches per frame.
- Inconclusive, not merged: a memo of recently invalidated clean ranges in
  `InvalidateRange`. The fps windows were 11.9 / 11.5 / 10.9 against
  11.2-11.6 before, and the phase counters were unchanged. The spread between
  windows of one binary (about 9%) exceeds the largest gain the change could
  give (about 6%). A repeat must compare the line share, not fps.
- Excluded for the beat 'em up: emulator-inserted dispatches. Its roughly 300
  dispatches per frame all come from guest `DISPATCH_DIRECT` and
  `DISPATCH_INDIRECT` packets.
- The remaining cost is spread across per-draw binding with no single item
  above about 8%. Reaching 60 fps on this title needs a cheaper contract for
  revalidating resources per guest batch, not another local optimization.

## Render pass continuation across draws (2026-10-12)

- Contract: a draw continues the render pass instance that the previous draw
  left open when its framebuffer and render pass are the same, and when
  beginning a new instance would neither clear, discard nor transition an
  attachment. Those conditions are: every attachment uses `LOAD`, its tracked
  layout equals the framebuffer's initial layout, there is no depth or stencil
  clear, and there are no custom sample locations. Skipping the begin
  therefore skips no barrier or load operation.
- How the pass is closed:
  - `CommandBuffer` owns the open instance. Every other recording path
    obtains its handle through `RecordOutsideRenderPass`, which ends the
    instance first and emits the attachment-write to shader/attachment-read
    dependency that used to follow every draw.
  - Sampled-image and storage-image barriers take the `CommandBuffer`, so a
    draw that samples a live attachment closes the instance before its
    layout transition.
  - Bindings, dynamic state and query scopes use `RecordState`, and draws use
    `RecordInsideRenderPass`.
  - `End()` closes the open instance.
- Cause found: the Unity fishing title records about 1,160 draws per frame, and
  each one began and ended its own render pass followed by a full memory
  barrier. Of 1.5 M passes in a census, 86% followed a pass on the same
  framebuffer with `LOAD` everywhere. GPU time was a fixed cost per draw:
  `rcs` busy measured 49% at both 1280x720 and 640x360.
- Verified on Intel Arc A770 (Xe KMD), `Fixed` 1280x720 + RenderTargets:
  - Unity fishing title, perf windows 5-7:
    - fps: 11.0 / 10.3 / 8.9 before, 11.4 / 11.2 / 11.6 after;
    - fence wait per draw: 17.7 / 18.1 / 20.5 µs before, 15.4 / 15.2 /
      15.1 µs after;
    - `rcs` busy over a 15 s sample in window 5: 29.2% after. The 49.3%
      before was sampled on the preceding build of the same branch, not on
      the immediate parent.
  - Window 5 counted 30,292 render pass begins and 316,174 continuations. The
    title is now bound by the command processor's CPU time.
  - Vulkan validation layer, with four errors filtered that also reproduce at
    the same point on the previous binary or come from pipeline creation:
    - `VUID-vkCmdDraw*-imageLayout-00344`: a draw samples its own color
      attachment;
    - `VUID-vkCmdDraw*-None-09600`: a depth layout mismatch at submit;
    - `VUID-RuntimeSpirv-OpEntryPoint-08743`.
    With those filtered, a 150 s run of the fishing title and a 115 s run of
    the racing title report no error. Because the emulator exits at the first
    validation error, a second pair of 150 s fishing-title runs logged every
    error to a file without exiting and without a filter:
    - before: 503 k draws, 6,374 `imageLayout-00344` (12.7 per 1,000 draws),
      5,900 `None-09600` (11.7), 20 `OpEntryPoint-08743`;
    - after: 579 k draws, 5,344 (9.2), 6,424 (11.1), 26;
    - no other VUID in either run. The continuation adds no layout error.
  - Strict sweep:
    - Status 1 with captures matching the previous binary: the watercolour
      platformer, the gothic action platformer, the ninja platformer, the
      pixel exploration title, the artillery title, the roguelite action
      platformer and the racing title.
    - The isometric roguelike stopped once with status 139: a guest-thread
      write to address 0x40 inside a host copy. This matches the signature of
      the intermittent null upload-buffer copy recorded below, but was not
      symbolized. Its rerun reached status 1 with matching captures.
    - The robot platformer is unchanged (no capture, as before).
- AMD Raphael (RADV):
  - The racing title's window 4 went from 20.0 fps (611 draws/f) to
    24.0 fps (572 draws/f).
  - The fishing title stops at 182-183 s with `VK_ERROR_DEVICE_LOST` on both
    the previous and the new binary.
- Graphics diagnostics (16 integration tests) pass, as do the focused unit
  suites (615 tests).
- Open defects:
  - AMD fishing-title device loss, reproducible at about 182 s. Fixed by
    "Runtime-built typed buffer descriptors" above.
    - The kernel reports a gfxhub page fault from `fc_script` on ring 24,
      client `SQC (data)` (a scalar data read) with permission faults,
      followed by a timeout on the `gfx_0.0.0` ring. RADV marks the graphics
      context "innocent", so the faulting submission is the emulator's own
      work on the other ring.
    - Direction: map the faulting address against the guest mappings and
      identify the last submission on that ring.
  - The beat 'em up title runs at 11.1-14.2 fps on Intel and 9.4-11.6 fps on
    AMD, with about 300 compute dispatches per frame, one per draw. It is not
    render-pass bound.
  - The fishing title's CP thread spends 7% in `GpuMemory::ResetHash` and 7% in
    `GpuDirtyPageTracker::Rearm` (through `BeginRead`), per draw.

## Depth-only compute HTILE clears (2026-10-12)

- Contract: the proven zero-word `ComputeMetadataFill` HTILE event (see the
  graphics handoff, "Compute HTILE fill restores coherent geometry") now
  becomes a Vulkan depth `CLEAR` for a depth-only target too. Whether the
  target has a stencil plane comes from the guest registers
  (`ResolveEffectiveStencilFormat`), not from the host format. A combined
  target still qualifies only as D32S8 with a guest stencil-zero clear in the
  same first use; other combined formats stay refused.
- Cause found: the racing title clears its 2048x1024 D16 shadow atlas each
  frame with this event. It was discarded, so the atlas kept earlier depth and
  reverse-Z `GEQUAL` rejected the new casters; the cars' shadows smeared over
  the track. The handoff records the viewport, in-shader bias and hardware
  depth-bias exclusions.
- Verified on Intel Arc A770, `Fixed` 1280x720 + RenderTargets, one strict
  run per title: the watercolour platformer, the gothic action platformer, the
  ninja platformer, the isometric roguelike, the pixel exploration title, the
  artillery title, the roguelite action platformer, the robot platformer and
  the Unity fishing title keep status 1; the racing title keeps status 1 on
  Intel and on AMD Raphael (RADV). Race captures show correct car shadows. The
  graphics diagnostics integration (17) and the graphics-state unit tests pass.
  Each title's last captures match its previous RenderTargets sweep, apart
  from scene timing and the artillery title's random map.
- Performance: unchanged. Two same-session strict runs at the harness
  default resolution, before and after the change, sampled the race every
  4 s while a user GPU workload was running: 25.6-52.5 fps before and
  25.9-55.6 fps after. A perf window at a fixed time offset measured 29.0 fps
  on Intel and 20.0 fps on AMD against 83-89 and 40.4 fps earlier, because a
  slower menu load moved that window to the race start, where the whole field
  is on screen (`draws/f` 575 against 132). That window does not compare runs
  whose load times differ.
- Repeat on the build with runtime typed descriptors: one 125 s strict
  racing-title run per host (`Fixed` + RenderTargets, a capture every 4 s,
  29 captures each). Every race capture on Intel (10) and on AMD (8) shows the
  car's shadow attached under the car. The wing and wheel shapes are stable
  between speeds and frames, and no smear trails behind the car. The edges
  show only ordinary shadow-map stepping. In the sweep on that build, the
  fixed perf window measured 96 fps on Intel and 24.5 fps on AMD, back at
  or above the levels before this change.
- Open defect found while excluding the viewport: `ResolveViewportDepth`
  (`GraphicsState.cpp`, the overload taking ZMIN/ZMAX) clamps the endpoints of
  the Vulkan depth range. That remaps depth linearly instead of clamping it:
  with range [0, 1] and ZMIN 0.5, depth 0.75 becomes 0.875 instead of 0.75.
  It is exact only when ZMIN/ZMAX contain the range, which holds for every
  target traced so far. Direction: keep the viewport range unclamped and
  apply ZMIN/ZMAX as a depth clamp range (depth clamp with a custom range
  where the device supports it; otherwise refuse narrower ranges).

## Render-target demotion under the RenderTargets scope (2026-10-12)

- Contract: scaling a color target is speculative. The first use that needs
  guest texels demotes it: its range is recorded, so it never scales again,
  and the scaled image is resampled into a guest-extent image that replaces
  it. `docs/render-resolution.md` lists the demoting uses and the remaining
  refusals. Depth is not demoted.
- Pieces:
  - a bounded demotion set (`RenderResolutionDemotion.cpp`, 256 ranges, then
    saturated: every range counts as demoted);
  - a scaled color candidate must also support blit source and destination
    for its format;
  - `GpuMemoryCreate.cpp` treats a render texture requested at the same range
    with only another host extent as create-from-objects plus retire, and the
    render-texture create path blits every layer (linear when the format
    filters linearly);
  - the render-target cohort demotes its committed scaled color members and
    keeps new members native instead of returning an unsupported plan;
  - the texture binding path demotes a scaled render texture selected for a
    storage view or for a stage whose sampling is refused, unless it is a
    color attachment of the same pass.
- Cross-queue ordering: the resample is recorded into the command buffer of
  the consumer, before its use, so it inherits the ordering the guest already
  gives that consumer's direct read.
- Measured with a temporary counter (removed) on Intel Arc A770 and AMD
  Raphael (RADV), `Fixed` 1280x720 + RenderTargets:
  - the watercolour platformer demotes four 0x870000-byte ranges, once each,
    at the binding path, and runs to the end of its 90 s route; captures match
    the `Display` scope run of the same scene. Intel 174 and 138 fps, AMD 53,
    64 and 54 fps.
  - the racing title demotes two ranges, once each, at the cohort and drives:
    Intel 83.3 and 89.1 fps in the drive window (two runs), AMD 32.6 fps.
    Captures show the same defective car shadow quads as `Native`.
  - the beat 'em up demotes nothing. AMD: 12.0, 11.6, 10.2 and 12.5, 10.8,
    10.2 fps against 13.0, 11.7 and 10.0 for a build of `5e6a9216` in the
    same session; p50 frame times match (77, 80-82 and 94-96 ms). Every color
    format RADV exposes as an attachment supports blit in both directions, so
    the new capability requirement does not change which targets scale there.
- `Fixed` + RenderTargets on Intel keeps status 1 for the watercolour
  platformer, the gothic action platformer, the ninja platformer, the
  isometric roguelike, the pixel exploration title, the artillery title, the
  roguelite action platformer, the racing title and the robot platformer.
  On AMD the same set keeps status 1 except the robot platformer; the racing
  title drives at 40.4 fps there.
- Open, found while verifying: the robot platformer on AMD stops at about
  78 s with `!create_all_the_same` (`GpuMemoryCreate.cpp:2186`): a 960-wide
  StorageTexture at 0x53bcf0000 crosses and contains eleven storage-buffer,
  storage-texture and render-texture parents. It stops the same way with a
  build of `5e6a9216` under `Fixed` + RenderTargets and with this change at
  `Native`, so it predates the change and does not depend on the scope.
  Direction: classify which parents the dispatch overwrites and which it
  reads, from a bounded dump of the parents' guest ranges and formats.
- Not done: depth demotion, and making RenderTargets the default (that needs
  full sweeps on both hosts and repeated runs of the roguelite action
  platformer on AMD).

## Offscreen render-target scaling, opt-in (2026-10-12)

- `RenderResolutionScope = RenderTargets` (`KYTY_RENDER_RESOLUTION_SCOPE`)
  extends `Fixed` from the display cohort to offscreen render textures and
  their depth when they match the registered display extent. `Display` stays
  the default. `docs/render-resolution.md` has the cohort, alias and read
  rules.
- Cause it targets. On AMD the beat 'em up draws about 320 sprites per frame
  into two 3840x2160 render textures and about 31 into a third with depth.
  Every consumer samples them with normalized coordinates. Limiting those
  draws to one quadrant in a removed diagnostic raised it from 4.1 to 8-11
  fps and cut GPU busy from 82% to 48%, so fill dominates.
- Alias evidence, from code reading:
  - GPU-owned render textures and depth targets never load from or write back
    to guest memory.
  - Storage-buffer and texture views of the same range are linked without a
    copy, and a storage buffer updates only from guest bytes.
  - So one exact buffer or texture view cannot observe or change the scaled
    texels. Depth accepts storage views of its planes for the same reason.
  - Anything else keeps the target native.
- Measured on AMD Raphael (RADV) at the beat 'em up gameplay windows, `Fixed`
  1280x720, with a build of the tree at `29047d27`:
  - RenderTargets: 13.4, 11.8 and 10.2 fps at 300, 335 and 364 draws per
    frame, 260 s, status 1.
  - Display: 6.9, 4.0 and 3.7 fps at 243, 316 and 321 draws per frame.
  - Captures stay healthy, with no seams or offsets.
- On Intel Arc A770 the beat 'em up is CPU-bound and stays flat under
  RenderTargets: 13.9, 12.5 and 10.9 fps against 14.2, 12.7 and 11.6 at
  `Native`. Its captures are correct.
- Refusals at this commit, on both hosts; both are resolved by the demotion
  entry below:
  - The watercolour platformer stopped at a compute storage access to a scaled
    render texture (`GraphicsRenderBind.cpp`, "storage access to a
    resolution-scaled image").
  - The racing title stopped at a cohort that pairs a committed scaled color
    target with a committed native depth ("mismatched_host_extent",
    `attachment_index=1`). A bounded diagnostic showed the depth is
    HTILE-compressed, so it was never a scaling candidate.
- `Fixed` + RenderTargets keeps status 1:
  - on Intel: the gothic action platformer, the ninja platformer, the
    isometric roguelike, the pixel exploration title, the artillery title,
    the roguelite action platformer, the robot platformer and the Unity
    fishing title;
  - on AMD: the isometric roguelike and the roguelite action platformer
    (three of three runs).
  - The other frontier titles were not run under this scope on AMD.
- Regression evidence for this change and the descriptor-cache bound below.
  Builds of the uncommitted tree, whose content matches `ba2288f3` and
  `29047d27`, keep status 1:
  - `Fixed` + `Display` on Intel for the watercolour platformer, the gothic
    action platformer, the ninja platformer, the isometric roguelike, the
    pixel exploration title, the artillery title, the roguelite action
    platformer, the racing title, the robot platformer and the Unity fishing
    title;
  - `Fixed` + `Display` on AMD for the racing title, the roguelite action
    platformer, the watercolour platformer, the isometric roguelike and the
    beat 'em up;
  - `Native` on both hosts for the same sets.
  - The mechanical-fist platformer still stops at the unresolved `Agc` import
    it hit before these changes.
  - Intel A/B at `Native` is neutral. The baseline was a dirty tree at
    `a45f6a70` carrying the indexed-lookup change:
    - racing title: 84.3, 90.1 and 85.9 fps against 90.7 and 87.6;
    - Unity fishing title: 10.5, 9.8 and 10.5 against 10.6, 9.5 and 10.6.
- The sweep wrapper used for frontier runs sets
  `KYTY_RENDER_RESOLUTION_MODE=Native`, while `scripts/run_guest.lua` defaults
  to `Fixed`. Earlier frontier numbers measured `Native` unless they name
  `Fixed`.
- Open, found while verifying:
  - The beat 'em up draws large white quads over a forest scene at native
    extent on AMD. They already appear in a dirty-tree build at `a45f6a70`,
    which predates these changes.
  - The roguelite action platformer on AMD stopped at about 93 s with
    "indirect register packet references invalid guest storage: class=0x13
    address=0x0000002000000001 count=7" (`GraphicsRun.cpp:1263`). It happened
    in two of three runs at `Native` with the RenderTargets scope set, before
    `29047d27` made the scope inert at `Native`. That earlier code recorded
    extra submission uses for its extent lookups.
    - Without the scope it passed six of six runs, and under `Fixed` +
      RenderTargets it passed three of three. The cause is not established.
    - The identical value in both failures points to a deterministic parse of
      stale or misaligned command words.
    - Next step: dump the packet window around the offset in a bounded
      diagnostic.

## Bounded descriptor-set cache (2026-10-12)

- Cause. Descriptor sets were freed only with a resource they reference.
  Under render-target scaling the beat 'em up ran fast enough to grow the
  cache to 261,632 sets in 512 pools. The trigger was compute sets binding
  two long-lived storage buffers in many combinations, about 13.7k resources
  in all. Then:
  - `vkCreateDescriptorPool` returned `VK_ERROR_OUT_OF_HOST_MEMORY`;
  - the failure was ignored;
  - RADV read offset 0xb4 of the null pool in `radv_AllocateDescriptorSets`
    and exited with status 139.
  This also explains the 0xb4 fault in the earlier quadrant experiment.
- Fix:
  - Each set records the submissions that used it.
  - Past 65,536 live sets, the 8,192 least recently used tracked sets leave
    the cache. They are freed through the deferred deletion queue once those
    submissions complete.
  - A failed pool creation now stops with its `VkResult`.
- Verified with a removed diagnostic. The run went 260 s with status 1 and 40
  trims. Every candidate set was tracked, pools settled at 129 instead of
  512, and peak RSS fell from 11.4 GB to 9.3 GB.

## FSR 1.0 presentation upscaling (2026-10-12)

- `PresentationFilter = Fsr` upscales the final image to the swapchain with
  AMD FidelityFX Super Resolution 1.0 (EASU, then RCAS). The headers are
  vendored unmodified under `source/3rdparty/fidelityfx_fsr1` (MIT).
  `PresentationFsrSharpness` (0 to 100, default 90) sets the RCAS strength.
  `docs/render-resolution.md` describes the pipeline and its limits.
- The passes run only when the final image fits inside the swapchain and is
  smaller on at least one axis. Otherwise the linear blit runs.
- Verified on Intel with a 1920x1080 window, `Fixed` 1280x720, and a bounded
  dump of the stage images in a temporary diagnostic that has been removed.
  The beat 'em up was upscaled from 1280x720 to 1920x1080, sharper than
  bilinear. Its mean channels matched a bilinear upscale within 0.004, so
  there is no transfer-function shift. At 1:1 the racing title differed from
  its re-encoded source by an MAE of 0.0044, which is the RCAS sharpening
  alone. The passes add work at 1:1 for no added detail, so equal extents
  skip them. The FSR cost against `Linear` at the same window size has not
  been measured.
- Not a performance fix on its own. `Fixed` with the default `Display` scope
  scales only the display attachment cohort; see the opt-in render-target scope
  above. On AMD the beat 'em up stayed flat: 7.1, 4.1 and 3.6 fps under
  `Fixed` against 6.9, 4.1 and 3.8 at `Native`, GPU about 80% busy. Its
  3840x2160 offscreen passes keep their guest size. That title opens VideoOut
  and sets 3840x2160 buffer attributes without querying the resolution or
  output status, so the reported display mode cannot lower it.
- Temporal upscalers (FSR 2+, FSR 4, XeSS) and frame generation are not
  offered. They need the renderer's motion vectors, depth and jitter. The
  FidelityFX SDK requirements are listed in `docs/render-resolution.md`.

## Indexed physical mapping lookup (2026-10-12)

- In beat 'em up combat on the AMD host, `PhysicalMemory::Find(vaddr)` took
  27% of the command-processor thread. It is reached through
  `KernelQueryMappedRange` and `KernelQueryMemoryProtection` from the
  GPU-memory hash and descriptor paths. Each call scanned all views (about
  26,700) and then all protection blocks (about 26,700).
- Views do not overlap: each holds its host pages until `CompleteUnmap`
  removes it. The lookup now takes the last view that starts at or below the
  address from the existing address index, including views pending unmap as
  before.
- Protection blocks also do not overlap, and every helper that changes them
  keeps them in address order. `Map` now inserts its block in order, and the
  lookup is a binary search.
- Equivalence: a temporary build computed the old and the new answer on every
  call. The beat 'em up on AMD (1,048,576 calls into combat), the Unity
  fishing title on Intel (720,896 calls) and the racing title on Intel showed
  zero mismatches.
- Measured against the previous build (`a45f6a70`) on the same routes:

  | Host | Title, window | Before | After |
  | --- | --- | --- | --- |
  | Intel | beat 'em up, combat perf-7/8/9 | 12.2 / 10.2 / 9.6 fps | 14.2 / 12.7 / 11.6 fps |
  | Intel | Unity fishing title, perf-4..7 | 6.9 / 10.2 / 10.1 / 9.6 fps | 10.4 / 10.5 / 9.5 / 8.3 fps |
  | AMD | beat 'em up, combat perf-7/8/9 | 6.6 / 3.9 / 3.8 fps | 6.9 / 4.1 / 3.8 fps |

  - The Intel beat 'em up p50 fell from 80-103 ms to 72-87 ms at the same
    draw counts.
  - The Unity fishing title keeps only about 620 views, so its result is
    within run-to-run variance.
  - On AMD the command-processor thread fell from 30% to 25% CPU, while the
    GPU's gfx engine rose from 77% to 83% busy. That scene is GPU-bound, so its
    frame rate did not move.
  - The racing-title pair landed on different scenes (142 and 360 draws per
    frame) and is not used.
- Intel frontier sweep with this change: the atmospheric platformer, the
  gothic action platformer, the ninja platformer, the roguelike dungeon
  crawler, the pixel exploration title, the artillery title, the robot
  platformer and the 2D title that dereferences guest pointers all reach their
  time limits as before.
- Open, not caused by this change: the mechanical-fist platformer often ends
  with a host access violation in `PthreadStaticObjects::CreateObject`
  (`Kernel/PthreadObjects.cpp:21`, reached from `PthreadMutexLock` and
  `PthreadMutexUnlock`). The guest passes the mutex address `0x58`, a member of
  a null object, and the static-initializer check reads it. Previous build:
  2 of 2 runs. This build: 2 of 3 runs; the third stopped at the known Gen5
  volume-layout refusal. This is likely the open object-lifetime race recorded
  for that title. Direction: find which guest object is null when the lock is
  taken, starting with the thread that took it.

## Shared physical device-address windows (2026-10-12)

- On the AMD host the beat 'em up never left its loading screen within its
  260 s route (2.0-3.5 fps, 3-4 draws per frame). Every submit paid RADV's
  validation of each imported memory object, and the title keeps about 6,000
  small direct-memory ranges, each imported on its own.
- A temporary discard census on that host (not committed) counted 55-70
  direct-memory allocations per second through the whole run, about 0.6 per
  submit. Windows that are dropped and rebuilt whenever an allocation reuses
  their pages would therefore thrash on this host.
- Change:
  - Physical ranges read direct memory through shared windows. A window is
    an aligned power-of-two interval of whole 2 MiB blocks, at most 64 MiB,
    imported once and used by every range whose pages it holds; windows are
    disjoint. A range adds table entries, not imports.
  - Kernel records each window's pinned interval
    (`KernelMapPinnedPhysicalWindow`, `KernelExportPinnedPhysicalWindowDmaBuf`,
    `KernelUnpinPhysicalWindow`). Every backing discard (allocation, release
    and the two unmap paths) now zeroes pinned intervals in place and
    punches only the rest. A punched page under a dma-buf or host-pointer
    pin kept serving the device while the CPU faulted in a fresh one.
  - `KernelExportPhysicalDmaBuf` is removed; graphics resolves the backing
    offset with `KernelResolvePhysical`.
- Tests:
  - New: direct memory released and allocated again under a window that a
    neighbouring range keeps imported reads zero on the CPU, and the device
    reads what the CPU then writes. With the in-place zeroing disabled the
    device read the previous owner's marker on RADV.
  - The test device now enables dma-buf import where the device offers it,
    as the runtime device does. Before, every physical device-address test
    failed on RADV (the device refuses shared host pointers); all 14 pass
    on both hosts. Full unit suite on Intel: 2,380 pass, 12 skipped. One
    audio rack test timed out once under the full suite and passed 3 of 3
    runs alone.
- Measured on the same routes, `KYTY_RUN_PERF=1`, base binary first or
  alternated, peak cgroup memory:

  | Host | Title | Window | Base (fps) | Windows (fps) | Peak MB base / windows |
  | --- | --- | --- | --- | --- | --- |
  | Radeon 610M, RADV | Beat 'em up | perf-2..5 | 2.7, 9.1, 5.2, 2.2 | 12.1, 11.5, 6.9, 9.3 | 5,026 / 5,152 |
  | Radeon 610M, RADV | Beat 'em up | perf-7..9 | 2.1, 2.2, 2.0 (loading) | 5.0, 3.8, 3.7 (in game) | |
  | Radeon 610M, RADV | Racing title race | perf-4 | 42.4 | 40.9 | 1,994 / 2,110 |
  | Arc A770, xe | Racing title race | perf-4 | 87.3 | 86.8 | 1,999 / 2,206 |
  | Arc A770, xe | Beat 'em up combat | perf-7..9 | 12.5, 10.8, 9.9 | 12.3, 10.5, 9.6 | 6,331 / 6,294 |
  | Arc A770, xe | Unity fishing title | perf-4..7 | 8.5, 10.6, 10.2, 9.5 / 8.1, 9.0, 9.6, 8.7 | 6.7, 8.4, 10.4, 9.3 | 4,031-4,914 / 4,126 |

  - The beat 'em up on AMD now leaves its loading screen and reaches the
    first in-game scene and dialogue at 230-314 draws per frame; the base
    binary stays on the loading screen at 4 draws per frame. The captures
    are correct.
  - The fishing title's windows run was one window behind the base run
    (its perf-5 has the draw count of the base perf-4), so its per-window
    rows are not paired.
- The Unity fishing title's frame-3 boot stall is not caused by this change,
  and is not specific to the excluded index-buffer change below: in 16
  interleaved 45 s boots per binary it stalled once with the windows and
  once with the base binary. A further 200 s windows run also stalled there.
  Open; it now has a base-binary reproduction.
- Frontier with the change:
  - AMD: the 2D title that dereferences guest pointers, the atmospheric
    platformer and the roguelike dungeon crawler reach the time limit.
  - Intel: the atmospheric platformer, the gothic action platformer, the
    ninja platformer, the roguelike dungeon crawler, the pixel exploration
    title, the artillery title and the robot platformer reach the time
    limit, with peaks of 2,783, 3,383, 1,195, 5,751, 1,323, 1,946 and
    3,544 MB. The mechanical-fist platformer stops at its known strict
    volume-layout refusal.
- Remaining on AMD: the beat 'em up's in-game scene runs at 3.7-5 fps.
  Not profiled yet.

## Native wave32 compute in whole host subgroups (2026-10-12)

- On the AMD host the robot platformer reached its PS logo level (102
  presents, agent phase `interactive`). The strict run then stopped at about
  60 s with `native-wave compute coordinate layout unsupported or
  inconsistent`.
- A bounded diagnostic named the dispatch: a wave32 compute program that reads
  wave state (`native_wave_sensitive`), with a 1x1x1 thread group, no LDS and
  no thread limits.
- The native route rebuilt each guest lane index as host subgroup id x 32 +
  subgroup lane. Full host subgroups need a host X that is a multiple of 32, so
  the route refused every guest group whose X was not. A group of fewer than
  32 lanes is one partial guest wave: the lanes past the group never launch on
  the hardware.
- Change: the host workgroup is now `(ceil(N / 32) x 32, 1, 1)` for a guest
  group of N lanes (`ShaderNativeWave32PhysicalLocal`). Guest coordinates are
  still rebuilt from the linear, X-first lane index. Lanes at or past N start
  with EXEC clear, which is the same rule as for lanes past the dispatch
  thread limits; the thread-limit test ANDs with it. `LocalSize` and
  `gl_WorkGroupSize` use the physical shape. The dispatch plan, the SPIR-V
  validator and the Vulkan subgroup attach all check the same shape.
  Translator version 131.
- Tests: the dispatch plan maps a 1x1x1 wave32 group to (32,1,1) and a 16x8
  group to (128,1,1). The Vulkan attach admits the padded shape and still
  refuses a host X that is not a multiple of 32.
- Verification. Unit suite: 2,380 pass. Boundary and table gates pass.
  Intel frontier sweep, one run each:
  - The atmospheric platformer, the gothic action platformer, the ninja
    platformer, the roguelike dungeon crawler, the pixel exploration title, the
    artillery title and the robot platformer reach the time limit, with peaks of
    2,845, 3,361, 1,424, 5,792, 1,291, 1,950 and 3,541 MB.
  - The mechanical-fist platformer stops at an unresolved graphics import. The
    same stop appears on runs of earlier binaries, alternating with its known
    stops.
  - The racing title races at 86.9 fps in a different scene (147 draws per
    frame, against 123 in the earlier baseline). It is a single unpaired
    run, so it is not a speed comparison. The Unity fishing title runs at
    8.6-11.0 fps, and the beat 'em up at 9.4-10.3 fps. Both are within their
    earlier ranges.
  On AMD:
  - The racing title races at 39.1 fps.
  - The 2D title that dereferences guest pointers, the atmospheric platformer
    and the roguelike dungeon crawler reach the time limit.
  - The beat 'em up runs at 2.2-3.0 fps against an earlier 2.4-3.4. This is
    the known per-submit import cost.
- Result on AMD: the strict run passes the former stop. It now stops at about
  60 s on `!create_all_the_same`. A 960-wide StorageTexture at
  0x53bcf0000 overlaps 11 live objects of a 26 MB transient pool: two
  CPU-uploaded StorageBuffers, two 1920x1080 RenderTextures (Crosses), a
  2432-wide StorageTexture, a 2432x1368 RenderTexture (Contains), and a
  640-wide StorageTexture (IsContainedWithin). This is open. The pool reuses
  the same memory across passes, so it needs an aliasing policy for transient
  GPU-owned memory, not another relation special case.
  On Intel the cold-boot form of this stop (an incoming 1920x1080
  RenderTexture over 14 pool objects) had a single blocker, a depth target
  wholly inside the new colour target. A colour target now reclaims a depth
  target it fully covers (2026-10-29, `docs/titles/robot-platformer.md`).
  That closes one relation, not the AMD case above.
- On Intel the same title stops presenting at about 26 s, before this
  dispatch. The command processor spends about 99% of its time inside the
  Intel Vulkan driver creating a compute pipeline from
  `GraphicsRenderDispatchDirect`, measured with the perf-event stack sampler.
  The process stays alive, which is why the frontier sweep counts it as
  reaching the time limit.
  - A bounded capture of each compute pipeline creation names the cause. It is
    not a hang. Two paired wave64 programs (16x16 groups) translate to block
    dispatcher modules of 321,491 and 346,836 words: 925 blocks and 353
    function variables. The Intel driver compiles the first in 32.2 s, and the
    second does not finish inside the 60 s window.
  - Smaller modules show the same superlinear cost: 104,131 words take 2.8 s
    and 126,719 take 3.6 s.
  - This is the compile-capacity limit recorded under the paired dispatcher
    entries below. Optimizer passes, native structuring, broadcasts and
    Workgroup materialization are already excluded there as sufficient fixes,
    so they were not repeated.
  - The emitted code re-derives the lane EXEC bit for every VALU write in both
    banks (about 12 operations per guest operation). That is a size lead, not
    a proven fix for the interference-graph peak.

## Physical device-address imports in whole blocks (2026-10-11)

- The racing title's physical ranges imported a chunk for every newly resident
  run. Guest writes reach those pages one or two at a time, so one 2 MiB range
  held 364 chunks for 455 imported pages. The title kept about 4,200 imports
  over only 241 GPU-visible physical views. On the AMD host each submit then
  cost about 4.6 ms, and the race issues 16 submits per frame (see the next
  section).
- A physical range now imports every 2 MiB block, counted from the range base
  and clipped to the range, that holds a resident page. Neighbouring blocks
  share a chunk up to the existing 64 MiB chunk bound.
  - Pages the import itself populates belong to the imported block, so
    preparation does not chase residency it created (the self-induced growth
    recorded on 2026-09-29).
  - A block with no resident page is not pinned.
  - The pages belong to the same live allocation, which is discarded only at
    allocation and release, so the GPU and the CPU keep seeing the same pages.
  - Flexible (snapshot) ranges are unchanged.
- Focused test
  `EmulatorGuestDeviceAddress.PhysicalImportCoversResidentBlock` covers:
  - Two separate writes in one block give one entry.
  - Repeated preparation adds nothing and leaves the untouched block
    unpopulated.
  - A write in the second block adds one entry.

  It fails without the change (two entries).
- Measured on the same routes, alternated runs, `KYTY_RUN_PERF=1`:

  | Host | Title | Window | Before (fps) | After (fps) |
  | --- | --- | --- | --- | --- |
  | Radeon 610M, RADV | Racing title race | perf-4 | 13.4, 15.4 | 40.0, 29.2 |
  | Radeon 610M, RADV | Beat 'em up loading | perf-3..4 | 6.0, 7.2 | 7.0, 5.7 |
  | Arc A770, xe | Racing title race | perf-4 | 99.3 | 102.6 |
  | Arc A770, xe | Unity fishing title gameplay | perf-4..7 | 10.6, 9.9, 9.8, 10.0 | 8.7, 8.8, 9.4, 10.7 |
  | Arc A770, xe | Beat 'em up combat | perf-7..9 | 10.4, 9.6, 8.7 / 10.9, 9.6, 8.5 | 9.7, 8.0, 7.2 / 10.9, 9.3, 8.4 |

  Notes on the table:
  - In the second AMD racing run the route went faster. Its perf-4 is a
    heavier race scene (270 draws per frame, against 170), and the race ended
    on "time over" within the run. Its captures are correct.
  - The beat 'em up's ranges are small and were already imported whole, so
    it does not change on either host. Its first Intel pair differed by
    10-17% with higher fence waits; the reversed second pair is equal.
  - The first Intel racing pair reached different scenes: 41.5 fps at 210
    draws per frame with the change, against 96.0 fps at 123 without. The
    base binary never reached the heavier scene, so a regression in heavier
    race scenes is not excluded on Intel.
  - From about 00:55 UTC another application loaded the host. That covers
    every Intel row, which widens their error bars. The AMD racing pairs ran
    before it.
- Peak run memory (cgroup `memory.peak`):
  - AMD beat 'em up: 3,161 to 3,530 MB.
  - Intel beat 'em up: 5,894-5,927 to 5,902-6,166 MB. The run limit is
    `MemoryHigh=7G`.
  - Intel racing title: the same within noise (1,929-2,321 against
    2,131-2,618 MB).
- The 2D title that dereferences guest pointers runs on both hosts with no
  import failure: 102-111 fps on Intel and 28 fps on AMD.
- Not verified: audio. From about 00:55 UTC another application was playing
  audio on the host. After that the audio probe measured decaying or no
  signal for every binary, including the base binary and one built without
  the two AJM commits. That excludes this change and those commits, but leaves
  audio unchecked for these runs.
- Frontier sweep with the change on Intel, one 90 s run each (150 s for the
  robot platformer), with peak memory:
  - The atmospheric platformer, the gothic action platformer, the ninja
    platformer, the roguelike dungeon crawler, the pixel exploration title,
    the artillery title and the robot platformer all reach the
    time limit.
  - Peaks: 2,514, 3,079, 1,164, 5,916, 1,320, 2,011 and 3,542 MB. On the base
    binary the roguelike dungeon crawler peaks at 6,176 MB.
  - The mechanical-fist platformer stops at 26-32 s with either binary:
    - Base (2 of 2): a strict volume-layout refusal at 32 s.
    - With the change: 2 of 3 runs crash in `PthreadMutexLock` on a guest
      mutex pointer of 0x58 at 27-28 s, and the third run is a strict import
      refusal. The crash is the open weak-pointer race recorded for that
      title (about 26 s). No device-address frame is on its stack.
- The Unity fishing title on AMD with the change: 24 fps in the menu window,
  then the same device loss at about 85 s. The failing submit is on the
  utility queue, whose context the kernel reports as innocent, and RADV
  creates one kernel context per queue. The faulting work is therefore on
  another of the emulator's queues.
- Remaining on AMD: the live count of GPU views (next section). The beat
  'em up holds about 6,000 small ranges, each one import.

## Guest device-address imports and per-submit cost on RADV (2026-10-11)

Open performance defect on AMD. Fragmentation within a range is fixed in the
previous section; the count of live ranges stays open.

- Host: Radeon 610M integrated GPU, amdgpu kernel driver, RADV
  (`VK_DRIVER_FILES` pointing at the RADV ICD). Strict runs, scripted routes.
- Measured frame rates on this host:
  - The racing title's race: 15.4 fps.
  - The beat 'em up: stays on its loading screen at 1.4-2 fps for the whole
    window.
  - The Unity fishing title: loses the device at gameplay load, about 88 s
    into the hold route (see the defect below).
- Temporary submit timers (not committed) around `vkQueueSubmit` in
  `CommandBuffer::Execute`
  (`source/emulator/src/Graphics/GraphicsRenderCommandBuffer.cpp`), on the
  beat 'em up:
  - The cost of one submit grows linearly with the number of live imported
    device memory objects: 0.34 ms at 879 imports, 5.78 ms at 6,895.
  - After about 90 s there had been 7,661 graphics submits and 12,819
    utility-queue submits, totalling 20 s and 29 s inside `vkQueueSubmit`.
  - The cost follows the import count. About 20 driver-allocated memory
    objects were live throughout, so their share was not measured. This is
    consistent with RADV passing every imported buffer object to the kernel
    on each submit when buffer device address is enabled.
- The imports are guest device-address chunks
  (`source/emulator/src/Graphics/GuestDeviceAddress.cpp`), one per resident
  run of a GPU-mapped guest range. Censuses at the same moment, roughly 90 s
  into the run:
  - Device-address registry: 6,168 live ranges and 6,365 chunks. Releases
    work: no range is overwritten or left overlapping, and every unmap or
    physical release removes its chunks.
  - Kernel: 12,458 live GPU-visible views (2.85 GB) and 7,642 direct-memory
    allocation blocks (3.26 GB). Of those blocks, only 5 are 64 MiB or larger.
    1.99 GB of the physical backing is populated.
  - The live set is therefore the title's own and keeps growing while it
    loads. On Intel it reaches about 12,000 imports at 150 s. The xe driver
    does not show the per-submit cost, but the count is not bounded there
    either.
- Exclusions:
  - Merging a new run with adjacent chunks of the same range does not help.
    Of 14,078 new runs, 13,784 were isolated physical runs and every sampled
    one was a whole fresh range (no chunk yet, offset 0).
  - Importing per allocation block does not bound the count: 7,642 blocks.
  - Merging exactly contiguous physical runs would save about 14%: 1,798 of
    12,800 imports touch the end of an earlier one.
- What would bound it: importing the physical backing in fixed windows.
  12,800 imports fall into 794 windows of 2 MiB, or 29 of 64 MiB. Two
  constraints stand in the way:
  - Every allocation, and every release with no remaining view, punches the
    backing (`DiscardSharedBackingRange`, `source/emulator/src/Kernel/Memory.cpp`
    in `AllocateUnlocked` and the release paths). A window that pinned those
    pages keeps the old ones, so the GPU would read stale data.
  - A window also pins and populates its unallocated gap pages.

  A window design has to invalidate on every discard, or zero pages in place
  inside pinned windows, and it needs its own lifetime rules for tables and
  publications.
- Discard census for the beat 'em up (2026-10-12): a temporary counter on
  the four `DiscardSharedBackingRange` sites (allocation, release with no
  view, and the two unmap paths), one strict 260 s run on the combat route.
  The guest's allocation pattern does not depend on the host GPU; this run
  was on the Intel host.
  - Loading (first 157 s): 28,220 allocation discards, 12,081 MB in total.
    The release and unmap sites together fired 14 times (77 MB).
  - Combat windows perf-7..9 (83 s): 91 allocation discards (36 MB), about
    one per second. The release and unmap sites did not fire.
  - So in combat on Intel the direct-memory layout is stable. Loading
    churns, and the AMD host spends its whole run loading (see "Shared
    physical device-address windows"), so windows dropped on every
    overlapping discard would thrash there. The implemented design zeroes
    pinned pages in place instead.
- Open defect: on the AMD host the Unity fishing title raises a GPU
  page-permission fault at gameplay load, about 88 s in. The fault is in the
  shader caches (SQC/TCP), at a different address each run, and the device is
  lost. The binary from before this session's changes does the same. Next
  step: take a native capture of the last submit before the fault and check
  its device-address table and resource descriptors against live imports.

## Range-query cache invalidation through compact spans (2026-10-11)

- A stack sampler on the Unity fishing title's gameplay (Intel A770, scripted
  hold route, 15 s window) put 6.9% of command-processor samples in
  `GpuMemory::CreateBlock` and 6.3% in `QueryOverlapsLocked`.
  - Every object creation and deletion calls `InvalidateRange` on the
    range-query caches. Each call walked all 4,096 slots of the overlap
    snapshot cache, about 1.4 MB of entries, to test one key per slot.
- `GpuMemoryRangeQueryCache` and `GpuMemoryAdaptiveRangeQueryCache` now keep
  a compact `[begin, end)` span per slot, as the materialization cache
  already does. An invalidation reads a full entry only where its span
  overlaps. The full-key overlap test and the lookup rules are unchanged.
- The same sampler afterwards: `CreateBlock` 1.0%, `QueryOverlapsLocked` 2.0%.
- Frame rate on the same routes, `KYTY_RUN_PERF=1`:

  | Title | Windows | Before (fps) | After (fps) |
  | --- | --- | --- | --- |
  | Unity fishing title (A/B binaries, alternated) | perf-5..7 | 9.6, 9.6, 9.5 | 9.1, 8.4, 10.4 |
  | Racing title race | perf-4 | 88.3 | 87.8 |
  | Beat 'em up | perf-4 | 11.9 | 12.5 |

  The racing and beat 'em up "before" values are the last recorded windows,
  not alternated runs. The change is within run-to-run noise in frame rate.
  Captures are correct.
- Why less command-processor work does not raise the frame rate: over a 20 s
  gameplay window the command-processor thread used 68% of one core and the
  render engine was busy 44% (`drm-cycles-rcs`). Neither is saturated. The
  title is bound by serialization between them: about 80 submits per frame,
  fence waits 19-23% and `WAIT_REG_MEM` 11-15% of the window.
- `EmulatorAudio.StandardSamplerRackDestroyWaitsForACallbackRunningOnAnotherThread`
  times out (10 s) in about one of four runs of the `EmulatorAudio.*` suite.
  It does so with and without this change, and it passes when run alone.
  Fixed since (ad8d4c76): a lease release woke the rack destroy only at
  zero pins, while the destroy waits for its own last pin.

## Table-loaded comparison samplers paired by instruction (2026-10-11)

- A sampler sharp read from a descriptor table through `S_LOAD` is registered
  twice: once as static metadata (slot 2, regular operation) and once as a
  dynamic sampler whose slot is its dword offset in the table. The image
  instruction resolves to the dynamic sampler. Its slot matches no texture
  slot, so `ShaderSamplerDepthComparisonEligible` refused comparison. Pure
  depth-reference samples then took the manual filter-then-compare path.
- The eligibility check now uses the parse's instruction pairing
  (`sampler_indices_mask`) first. A sampler qualifies only when every image it
  is paired with is a normalized, pure depth-reference 2D view. The slot match
  and the all-descriptors fallback still apply to samplers with no pairing.
  The same answer drives the translator's Dref lowering and the bound
  `VkSampler` compare state, so the two stay consistent. Translator identity
  advances to 130.
- An env-gated, temporary check computed the old and new answers on every
  call during strict runs (Intel A770):
  - The racing title: every mismatch was its two shadow receivers' sampler
    (dynamic slot 4) moving to the comparison path. All 8 receiver modules now
    lower to `OpImageSampleDrefExplicitLod`, with no manual path left, on a
    clean build.
  - The Unity fishing title: about 112,000 mismatches in 4.2 million calls, all
    one shape. One sampler compares a depth-reference image and also filters a
    regular image. The old slot match enabled comparison on that shared
    `VkSampler`, and sampling a regular image through a comparison sampler has
    no defined result in Vulkan. The new check keeps the non-comparison
    sampler. Captures on the same route differ from the previous HEAD only in
    animated regions.
  - The beat 'em up: 0 mismatches.
- Strict runs on the checked build reached their bounds: the Unity fishing
  title 202 s, the beat 'em up 162 s, the racing title 126 s. Twelve
  interleaved 110 s racing runs with and without the change all reached the
  rolling start. Across the earlier runs the change hung once in 10 runs at
  race load (frame ~17620), against 0 in 8 without it, which does not separate
  the two. It is recorded as an open intermittent on that route.
- Frame counts at 110 s average 23,012 with the change and 22,993 without; load
  time dominates that window, so this shows no measurable difference, not a
  race frame rate.
- 2,379 unit tests pass, including a pairing contract for a table-loaded
  depth-reference sampler.
- Open in the racing title: a distance-centred dark disc and curved bands on
  the road around the camera, and stepped shadow edges. Both appear identically
  with and without this change, so it does not fix the visible shadow defect.
  Excluded for them:
  - Caster depth bias: front and back enabled with offset -4 and scale -40
    (slope -2.5 after the `/16` scale shared by three independent
    implementations), 16-bit unorm DB format (`NEG_NUM_DB_BITS` -16).
  - Atlas layout: two 1024x1024 cascades in a 2048x1024 D16 target, with
    viewports and scissors matching it.
  - A per-frame copy of the shadow map: it is bound directly as depth, so it
    has no measured frame-time cost.
  - Later exclusions (frame mismatch of the cascade matrices, bias magnitude,
    depth clip versus clamp, cross-submit hazards, a second host image for
    the atlas) are recorded with their measurements in the graphics handoff.
    The disc is the receiver's cascade-0 region holding real road depth with
    a shortfall between about 32 D16 units and 1/256.
- Next step: read back one receiver's reference and texel inside the
  cascade-0 region in a disc frame, and compare its interpolated world
  position with the caster vertex of the same road triangle.

## Dynamic scalar-load spans memoized per program (2026-10-11)

- `ShaderDynamicSLoadScalarSpan` scanned the whole program for every storage
  buffer reached through a dynamic descriptor load, on every draw. Its result
  depends only on the program and the mapping's load PC, last consumer PC,
  destination register and dword count.
- The per-program `ShaderCodeResourceMemo` now keeps that result. The caller
  folds it in with the same maximum the scan used, so required bytes and the
  dynamic-offset flag are unchanged.
- Verified on the racing title's moving race (Intel A770):
  - An env-gated, temporary equality check compared the memoized and the
    direct result on 7.4 million calls with no mismatch.
  - The function left the command-processor thread's top samples (1.5%
    before).
  - Three 200 s strict runs: two held to the bound. One ended at 183 s on
    the open depth-reference refusal below, which is outside the storage
    path this change touches.
- 2,378 unit tests pass.
- Open, intermittent (1 of 4 runs on this tree, 0 of 7 earlier): a
  comparison sample of a 1x1 16-bit unorm depth image at an address that a
  60x33 render target in use overlaps stops the run with
  `unsupported depth-reference image binding ... materialize=depth-unsupported`
  (`GraphicsRenderBind.cpp`, `ResolveDepthReferenceImageView`). The overlapping
  object's dependencies were not complete when it was bound, so ordering
  against the producing submit is the first lead.

## Instruction type names resolved once (2026-10-11)

- Per-draw shader analyses classify instructions by name prefix
  (`ShaderInstructionTypeStartsWith`), mostly from `ShaderGetInputInfoPS`
  through `ShaderScalarLoadNeedsGuestAddress`, and from
  `ShaderHasUnboundBufferLoad`. Each call resolved the enum name through the
  generic enum reflection.
- `ShaderInstructionTypeName` now reads a table built once over the enum
  range. Names and prefix results are unchanged.
- Measured on the racing title's moving race (Intel A770, task-clock samples
  of the command-processor thread over 20 s):
  - `ShaderInstructionTypeStartsWith` fell from 4.5% to 0.7% of samples.
  - The thread's share of process samples fell from 87.3% to 82.9%.
  - Frame rate stayed within the route's scene variation (28-42 fps at
    405-619 draws per frame).
- 2,378 unit tests pass.
- The remaining per-draw shader analysis on that thread is about 6%:
  `ShaderParseUsage2` 2.4%, `ShaderCollectDynamicScalarResources` 1.7% and
  `ShaderDynamicSLoadScalarSpan` 1.5%. It depends on the program and not on
  the draw, so it is the next memoization target.

## Materialization range scans per draw: excluded (2026-10-11)

- On the Unity fishing title's command-processor thread, `GpuMemory::ResetHash`
  took 4.8-6.2% of samples. It is called once per draw for each render-target
  attachment, and its cost is the scan of the 2,048 materialization spans.
- Tried: skip the scan when the range lies inside a recently scanned range
  and no entry was stored since that scan (invalidation only removes
  entries, so the skip is exact).
- Result: `ResetHash` still took 5.5% of samples. Every draw stores at least
  one materialization between two invalidations of the same attachment, so
  the skip never fired. Discarded.
- The next work on this site needs a span index that answers overlap without
  visiting every slot.
- Tried on 2026-10-12, together, and measured as one change:
  - visit only the slots stored in the current epoch, with swap-remove on
    invalidation;
  - classify `SLoad` instruction types from a table built once, instead of a
    mnemonic prefix compare per instruction and draw.
- Result on Intel, unchanged route, perf-5..7: 10.5, 10.5 and 10.3 fps
  against 10.6, 10.3 and 10.8 fps. Within run noise. Reverted.
  - The `ResetHash` share was not profiled again, so this does not show that
    the scan cost went away. The cache is near full during gameplay, so
    visiting live slots still visits most of them.
- A frame-pointer profile of the same window put `GraphicsRenderDrawIndex`
  at 73% of on-CPU time on the command-processor thread:

  | Path | Inclusive |
  | --- | --- |
  | `BindDescriptors` | 32% |
  | `GpuMemory::CreateObject` | 21% |
  | `ShaderGetInputInfoPS` | 10.6% |
  | `CaptureTransientSnapshotBuffer` | 10% |
  | `GpuDirtyPageTracker::BeginRead`, almost all in `Rearm` | 6.8% |

  - In steady state `Rearm` walks every page of an already armed range, one
    table lookup and one failed compare-exchange per page.
- The window averages about 63 µs per draw at about 1,160 draws per frame,
  plus about 21 ms per frame of fence waits that an on-CPU sampler does not
  see. 60 fps would need about 14 µs per draw. That calls for reusing
  per-draw binding work across draws, not for trimming single leaves.

## Index buffer objects through the mapping: excluded (2026-10-11)

- A fence-wait backtrace counter over the Unity fishing title's 200 s route
  (Intel A770) attributed the waits as follows:

  | Source | Share of waits |
  | --- | --- |
  | `UtilFillImage` texture creates from `PrepareTextures` | 32% |
  | `WAIT_REG_MEM` completing the current producer submission | 28% |
  | Device-address draw retry (`RetryGuestDeviceAddressDraw` in `DrawIndex`) | 19% |
  | Index buffer object create/update (`UtilCopyBuffer`) | 14% |

- Tried: index buffer objects in host-visible coherent memory, written
  through the mapping, the same contract as the vertex buffer objects.
  - Fence waits fell from 43.6 to 33.6 per frame, and fence time from 21.7
    to 15.8 ms per frame.
  - Frame rate was neutral: perf-5 ran at 10.7 fps with 1,158 draws per
    frame, as before.
  - The title's boot stalled at frame 3 in 4 of 16 runs, against 0 of
    about 25 runs before the change and 0 of 12 runs after reverting it.
    In the stall, the command-processor thread was runnable inside the
    driver's graphics pipeline creation (`CreatePipelineInternal`), and
    every other thread waited.
- Reverted, root cause unknown. The waited utility copy changes the timing
  around pipeline creation; that path needs its own investigation before
  index uploads drop the fence again.
- 2026-10-17: the same frame-3 boot stall occurred in 2 of 10 boots. Both
  stalled before any index buffer was bound (see "Index snapshots over
  linked surfaces"), so the stall can occur without the index upload path.
- The Unity fishing title's frame time is per-draw binding work at about
  1,160 draws per frame: resource binding 40-44%, texture descriptors 18%,
  state setup 16-18%. Removing fence waits alone does not move it.

## AJM batch input budget (2026-10-11)

- After the resample-marker fix, the beat 'em up's strict combat run ended
  at 307-329 s with "batch exceeds the host write-range capacity".
- An opt-in capture showed what happened before the failure:
  - The first refused batch held 36 jobs, 8 of them ATRAC9 decodes of short
    effects (1,792 input bytes, 12,288 output bytes, stereo), so 65-77
    superframes of 128 bytes each.
  - The host refused any batch start that decoded more than 64 ATRAC9
    superframes in total, returning `AJM_ERROR_OUT_OF_RESOURCES`.
  - The guest kept appending to the same batch and retried. The start
    failed 75 times, the batch grew to 872 jobs, and it then crossed the
    write-range capacity.
- The 64-superframe count had no guest evidence behind it. The direct
  decode preflight now bounds the ATRAC9 input admitted by one batch start
  by the same 1 MiB input bound as the largest single direct job.
- Test: one start of 72 one-superframe decodes is admitted, and each result
  reports its superframe consumed.
- Result: the next strict run reached the 320 s bound with no AJM refusal
  and no error. Combat windows perf-7..9 ran at 11.8, 10.2 and 9.2 fps,
  which is neutral.
- Open defect: when `AjmBatchStart` fails, the jobs of that batch stay
  queued under its address (`source/emulator/src/AudioAjm.cpp`, batch jobs
  are erased only on a successful start). A guest that appends to the same
  batch after a refusal therefore accumulates jobs until a capacity check
  fails. Direction: capture the guest's retry contract and decide whether a
  refused start must consume or keep its jobs.

## AJM combined resample markers (2026-10-11)

- The beat 'em up's strict combat run ended at `SetResampleParametersEx`.
  An opt-in capture at the rejection recorded:
  - ATRAC9, instance flags `0x1002`.
  - Ratio one, zero increment, flags three.
  - The fresh initialize-then-clear window: no prior profile or decode.
  - A finite gapless stream of 3,072 frames with 256 priming frames.
- Flags three sets both previously evidenced bits:
  - Bit zero: the reset marker of a fresh stream.
  - Bit one: the end marker on a finite stream's last calls, from the
    current ratio.
- On a stream whose first call is also its last, the cleared stream's
  current ratio is the neutral one. Flags three is therefore admitted only
  for the neutral profile inside the reset window. `GetResampleInfo` accepts
  the stored value.
- Flags are admission qualifiers only; resampled output does not depend on
  them.
- The former `UnknownFlag3` refusal scenario asserted exactly this observed
  sequence and was removed. A positive gapless case and two refusals
  replace it: flags three at a non-unity ratio, and flags three after a
  profile closed the window.
- Result: the next strict run passed the marker and reached 307 s, with
  non-zero output RMS. It then stopped at the AJM batch write-range
  capacity, which is the next item.

## Vertex buffer objects without a staging fence (2026-10-11)

- Beat 'em up combat baseline (Intel A770, 260 s route, windows perf-7..9):
  8.0, 7.4 and 6.6 fps, p50 122-142 ms, 257-350 draws and 262-343 submits
  per frame. Fence waits took 10.6 s of a 26 s window.
- A fence-wait backtrace counter attributed 71% of all waits to
  `UtilCopyBuffer` inside the vertex buffer object's update.
  - Every create or update allocated a staging buffer, then submitted a
    one-shot utility-queue copy and waited for its fence.
  - It ran on two paths: from `BindVertexBuffers` when the title binds
    vertex data that a compute dispatch wrote as a storage buffer, and from
    the storage write-back at end-of-pipe, which refreshes the linked vertex
    objects.
- Excluded on the same route:
  - `WAIT_REG_MEM` totalled 30 ms per window; its waits take the
    consolidated barrier path.
  - The guest device-address storage write-back fired 24 times in a full run.
  - The guest device-address snapshot-reader wait fired three times.
- Vertex buffer objects now use the transient snapshots' host-visible,
  coherent memory, and update writes guest bytes through the mapping.
  - Coherent host writes are visible to every later submission, which is
    the ordering the waited copy provided.
  - In-flight readers were unsynchronized before as well.
  - On the A770 both kinds resolve to the same system-memory type.
- Measured on the same routes:

  | Title | Windows | Before (fps) | After (fps) | Notes |
  | --- | --- | --- | --- | --- |
  | Beat 'em up combat | perf-7 | 8.0 | 12.0 | Submits fell from 262 to 5 per frame; upload time from 7.8 s to 0.08 s per window |
  | Unity fishing title | perf-5..7 | 10.7, 9.6, 10.1 | 10.7, 10.3, 10.6 | |
  | Racing title | perf-5/6 | 43.0, 42.6 | 36.5, 36.5 | See below |

  - The racing title's windows did not land on the same scene (381-413 versus
    468-479 draws per frame). Its draw-processor cost per draw fell from
    47.2 to 45.9 µs, and it keeps only 4 to 5 vertex buffer objects alive.
- Remaining waits in beat 'em up combat:
  - About 1,500 fence waits per window still take 6.8 s.
  - The next site is the full quiesce on guest direct-memory release:
    `release_direct_memory` → `GraphicsInvalidateGpuMappingRanges` →
    `RunQuiesced`.
- The index buffer object keeps the same staging copy and fence. The Unity
  fishing title creates about 1,600 index buffer objects per window.
- Open defects:
  - `AudioAjm.cpp:271` rejects `SetResampleParametersEx` and ends the beat
    'em up's strict run in combat (2 of 4 runs, at 248 and 269 s). The faster
    combat makes it more likely to reach that point. Still open on
    2026-10-14 (1 of 3 runs, near frame 706): the refusal is the profile
    admission `IsAjmResampleProfileAdmitted` (`AudioAjm.cpp:2580-2583`).
    Direction: capture the refused job's ratio, increment and flags at that
    point and extend the admission only from that evidence.
  - Beat 'em up combat shows a flat lilac parallelogram above the companion,
    probably a bubble or prompt drawn without its content.

## Atomic container reference counts (2026-10-11)

- In the Unity fishing title's gameplay profile, mutex lock, trylock and
  unlock were 10.8% of the command-processor thread. Most callers were
  `Core::Vector::Add`, `String8` construction and container copies.
- `RefCounter`, the base of every `SimpleArray`, took a `Core::Mutex`
  around each reference-count read or change. Each array also heap-allocated
  that mutex when it was constructed.
- The count is now one `std::atomic`.
  - Copy-on-write copies before it drops its reference. The old order
    released first and copied afterwards, which could read a freed array if
    another owner released at the same time.
  - The lock never protected the array contents, so concurrent mutation of
    one container was not synchronized before either.
- `ShaderInstructionLoweringPreconditions`, which runs for every instruction
  of every NGG front proof, built an allocated mnemonic string per
  instruction. It now uses the shared MUBUF/MTBUF table and non-allocating
  prefix tests.
- The two changes were measured together. Same route, gameplay windows 5-7:
  - The title went from 8.2-9.4 to 9.6-10.7 fps (p50 104-114 to 93-99 ms),
    and the capture is correct.
  - The racing title's race window rose from 82.9 to 88.3 fps.
  - The beat 'em up rose from 11.1 to 11.9 fps.
  - Both captures are correct.
  - The full unit suite passes (2377 tests).

## Vertex snapshots from the first fetched record (2026-10-11)

- The Unity fishing title copied about 48 GB of guest memory per 26 s
  gameplay window, almost all of it command-buffer vertex snapshots. A
  temporary per-site counter over 10 s showed:
  - 36.5k fresh vertex captures, 14.0 GB in total.
  - 11.3k of them (10.0 GB) reused the base address of an earlier snapshot
    in the same command buffer, with a larger size. The guest declares a
    vertex range that grows from draw to draw over one shared buffer, so
    each capture copied again from record 0.
  - No capture repeated an earlier base and size with changed contents.
  - Only 373 captures (0.3 GB) fit inside an earlier snapshot. Reusing a
    contained view with an explicit offset would recover about 2% of the
    bytes on this title; it was not implemented.
  - The declared range always equalled the captured size, so capturing the
    whole declared range would not help either.
  - No index scan reached the restart value.
- Every vertex binding steps per vertex, and the draw's vertex offset and
  binding offset are unchanged. A draw can therefore fetch only records
  `[first, last]` of its index (or linear vertex) range.
  - The snapshot now copies only from the first fetched record. Bytes are
    placed at their own offsets in a buffer of the same size, so the
    shader sees the same addresses.
  - The bytes before the first record hold no guest data. The entry records
    where its snapshot begins.
  - Exact reuse requires an earlier snapshot that begins at or before the
    request, and compares only the requested range inside the same
    dirty-page transaction.
  - Index, storage and depth/stencil-copy captures still start at byte 0.
- Same route, gameplay windows 5-7:
  - Uploaded bytes fell from 47.5-49.2 GB to 10.5-11.9 GB per window.
  - Snapshot upload time fell from 2.8 s to 1.0 s per window.
  - The title measured 8.2-9.4 fps (p50 104-114 ms), against 8.4-8.7
    before. The capture is correct.
- Controls, with correct captures: the racing title's race window measured
  82.9 fps and the beat 'em up 11.1 fps.
- Open defect, made wider by this change:
  - In `GraphicsRenderDraw.cpp`, the indexed draw computes the vertex range
    from live guest index memory (`ResolveIndexedVertexRecords`, line 1640).
    It captures the index snapshot later (line 1767), outside that read.
  - If the guest rewrites indices in between, the draw uses indices whose
    range was never scanned. Records above the scanned maximum already read
    the zeroed tail. Records below the scanned minimum now read stale bytes
    from a recycled entry.
  - Suggested direction: capture the index snapshot first, and derive the
    range from the captured bytes.
- Open defect, unchanged: in `ShaderComputeWaveAnalysis.cpp` (line 1197),
  the native lowering admission tests the prefix `Tbuffer`. The mnemonic is
  `TBuffer`, so MTBUF instructions are never classified as memory there.
  Fixing it changes which programs are admitted. It needs its own focused
  test and a strict run.

## Per-draw scan costs (2026-10-11)

- Two per-draw scans on the command-processor thread were removed from the
  Unity fishing title's profile.
  - `ShaderVectorBufferDescriptor` classified every instruction of the
    program as MUBUF or MTBUF by comparing its type name, on every draw.
    The classification is now a table built once from the same names.
    Name comparison fell from 5.1% to 2.2% of the thread; the remainder
    comes from other callers.
  - `ResolveIndexedVertexRecords` found the index range in a loop that
    switched on the index width per element. It now runs one loop per width,
    which the compiler vectorizes. The function left the profile (5.7%
    before).
- Same route, gameplay windows 5-7: the title went from 8.0-8.1 to 8.4-8.7
  fps (p50 121 to 112 ms), and the capture is correct.
- Controls, both within run-to-run noise and with correct captures:
  - The racing title's race window measured 81.0 fps.
  - The beat 'em up measured 11.2 fps.

## Descriptor-set reverse index (2026-10-11)

- `DescriptorCache::FreeDescriptor` scanned every cached set, each several
  KB of resource ids, whenever an image or buffer was destroyed. On the
  Unity fishing title, the image variant was 7.1% of the command-processor
  thread, and nearly all of another thread's samples went there as well.
- The cache now indexes live sets by the unique id of every image and
  buffer they reference. Images and buffers share one id counter.
  - A release looks up candidates, applies the same per-variant reference
    rule as before, and frees the sets in index order.
  - Insertion, release and reset keep the index in sync.
- Same route, gameplay windows 5-7: the title went from 7.2-7.3 to 8.0-8.1
  fps (p50 121 ms, p95 132-146 ms), and the capture is correct.
- Controls:
  - The racing title's race window rose from 79.6 to 83.1 fps.
  - The beat 'em up held at 11.5 fps.
- Open defect, not changed:
  - In `GraphicsRenderDescriptor.cpp`, the image release rule
    (`FreeDescriptor(VulkanImage*)`) does not test
    `textures2d_sampled_depth_id`.
  - A set that references a destroyed image only through a depth-sampled
    slot therefore stays cached until reset.
  - Unique ids are never reused, so the set cannot be matched again. It
    only keeps its pool slot.
  - Suggested direction: include the depth-sampled ids in the rule after
    checking that a depth sample view owns no other lifetime.

## Transient tail clearing (2026-10-11)

- When a command-buffer transient entry is larger than the bytes it
  receives, `Commit` zeroes the rest so reads past the logical size see
  zero. It cleared the whole tail on every commit. On the Unity fishing
  title, that `memset` was about 4% of the command-processor thread
  (`CaptureTransientSnapshotBuffer` from vertex binding).
- Each entry now records where its possibly non-zero bytes end. A new
  entry counts as non-zero to its full size. Uploads and capture attempts,
  including refused ones, raise the mark before they write. `Commit` clears
  only `[size, mark)` and then lowers the mark to `size`. Only host uploads
  and captures write these read-only entries, so every byte past the
  logical size still reads as zero.
- Same route, gameplay windows 5-7: the `memset` samples fell from 601 to
  259, and the title went from 6.6-7.2 to 7.2-7.3 fps (p50 128 ms).

## Range-filtered label fence snapshots (2026-10-11)

- A sampler that records the user stack showed where the mutex samples on
  the command-processor thread of the Unity fishing title came from. About
  13% of that thread was `LabelFenceRegistry::Snapshot`, called by every
  label-aware upload. Each call copied the whole registry, where entries
  stay until unmap, into `Vector`s whose `Add` takes a lock per element.
- `Upload` and `Copy` use only destinations that overlap the object, and
  `MemcpySkipAbsoluteRanges` already drops holes outside the copied range.
  `Snapshot` and `SnapshotExcluded` now take that range and return only
  the overlapping entries, so the result does not change.
- Same route, gameplay windows 5-7, with the shader memo in place and the
  lap timers compiled in: 6.1-6.2 to 7.3-7.6 fps.
- Clean build with both changes, against the materialization-span run:
  - The Unity fishing title went from 5.5-5.8 to 6.6-7.2 fps, and p50 frame
    time from 169 to 131 ms. The capture shows the same scene.
  - The racing title's race window went from 69.8 to 79.6 fps, with p95
    falling from 58 to 44 ms.
  - The beat 'em up's late window went from 11.3 to 11.6 fps.
  - The command-processor thread is still the limit, at about 81% CPU while
    the render engine is about 30% busy.
- Open items:
  - The registry size was not measured.
  - `Register`, `Complete` and `NeedsUpload` remain linear scans.
- Next costs on the same thread, ranked:
  - `memcpy` in `GpuMemory::CaptureSnapshotReadOnlyBuffer`, from the
    display and depth-only resolution cohorts, plus `memset` in
    `CommandBuffer::CaptureTransientSnapshotBuffer`, from
    `BindVertexBuffers` and `MaterializeRenderColorInfo`: about 18%
    together. The stripped libc reports these routines under the wrong
    symbol.
  - `DescriptorCache::FreeDescriptor`: 5.8%.
  - Indexed vertex-record scans: 5.7%.
  - Dirty-tracker rearm: 4.9%.
  - `ShaderInstructionTypeStartsWith`, a name-string compare from the
    assembled buffer-descriptor scan: 4.8%.
  - `GpuMemory::ResetHash`: 4.2%.

## Per-program shader resource analyses (2026-10-11)

- Lap timers in `ShaderParseUsage2` on the Unity fishing title (gameplay,
  about 7,000 pixel-shader parses per second) put about 1.1 s per 10 s
  in storage-use, direct-image and sampler-operation scans and 0.7 s in
  the consumer scans of dynamic scalar loads. These results depend only on
  the program code and a start register. The entry values come from the
  code's own cached scalar flow.
- The pixel-shader analysis cache entry now owns a `ShaderCodeResourceMemo`
  next to the code and scalar flow. It holds those results per start
  register, plus the consumer analysis of every whole-descriptor S_LOAD
  computed once per program. Descriptor words, EUD spans and table reads
  stay per draw. Vertex, compute and fold-capture callers pass no memo and
  analyze directly.
- With the lap timers compiled in, the scans fell from 368/412/309 ms to
  9/101/37 ms per interval, and the dynamic scalar-load lap fell from 720 ms
  to 165 ms. Gameplay fps went from 5.5-5.8 to 6.0-6.3. The S_LOAD part
  alone gave no measurable fps change, because the label snapshot below was
  the larger cost on the same thread.

## Materialization range invalidation (2026-10-11)

- A user-space IP sampler on the command-processor thread of the Unity
  fishing title (gameplay, 15 s) put 8.6% of its samples in
  `GpuMemory::ResetHash`. Each draw resets the hash of its attachments, and
  every reset walked all 2,048 materialization cache entries, about 450 KB
  of full keys, to drop the overlapping ones (about 7 us per call).
- The cache now keeps one compact `[begin, end)` span per slot that covers
  all of the key's ranges. Invalidation scans those 32 KB and checks the full
  key only where a span overlaps, so the result is the same exact per-range
  check. The existing cache tests cover disjoint, multi-range and adjacent
  keys.
- Measured on the same route, gameplay windows 5-7: p50 frame time 185-187 ms
  to 169 ms, 5.0-5.3 to 5.5-5.8 fps. The gameplay capture is unchanged. The
  racing title (69.8 fps race window) and the beat 'em up (11.3 fps late
  window) show no regression.
- The same profile ranks the next costs: per-draw shader resource analysis
  in `ShaderParseUsage2` (about 21% in storage-use, SGPR-liveness and
  dynamic scalar-load scans that depend only on program code), mutexes
  (about 12%), dirty-tracker rearm (3.3%), indexed vertex-record scans
  (3.2%) and label fence snapshots (3.1%).

## Dirty-tracker identities revoked by unmap (2026-10-11)

- In gameplay on the Unity fishing title (held-cross route), every
  `stable_buffer_create` fell back (1,359 of 1,359 per 26 s window) and
  content hashing read about 48 GB per window, all of it through the hash
  fallback. A temporary build counted registration refusals by reason: all
  were the page identity budget, with the table at 131,072 identities and
  only 104-135 live ranges. No range was marked fallback after registering.
- Classifying the table: 102,960 identities were retired pages whose token
  an unmap had already revoked, 11,984-15,022 were retired with a live
  token, and 13,092-16,225 were referenced. Those revoked identities had
  retired with a live token and were unmapped afterwards.
- A revoked token restores nothing. A late fault over such an identity
  fails the captured-writable check and is reported untracked, which is the
  same result as having no slot. `UnregisterRange` already frees untokened
  pages at once on that basis. Admission now frees retired, unreferenced
  identities with a revoked token when the budget would otherwise refuse
  a registration. A publisher-side counter gates the sweep, so a refusal
  with nothing revoked costs no scan. The sweep runs on the registration
  thread under the registration mutex and frees each slot through the
  existing identity-writer and restorer fence. Retired identities with a
  live token keep their late-fault evidence, and the budget is unchanged.
- Measured on the same route, gameplay windows 5-7: fallback hashing went
  to zero, all hashing fell from about 48 GB to 5.3 GB per window,
  `stable_buffer_create` captured 1,345 of 1,345, and the frame rate went
  from 4.7-5.0 to 5.0-5.3 fps. Gameplay captures are unchanged. The racing
  title (68.4 vs 70.3 fps in the race window) and the beat 'em up (10.4 vs
  10.7 fps) are unchanged within run noise.
- Open: the Unity fishing title is still bound by per-draw resource binding
  (41% of the window), state setup (24%) and about 31 GB of uploads in
  430,000 calls per window. Retired identities with a live token still count
  against the budget. The run audio probe measured silence on the racing
  title and only a few seconds of signal on the Unity fishing title, in the
  baseline and the change runs alike; this was not investigated here.

## Physical view index and residency sweeps (2026-10-11)

- On the beat 'em up, guest device-address preparation took about 15% of the
  run, about 40% of command-processor time. Each change in physical
  population starts a residency sweep, about 13 per second. A sweep took
  about 12 ms: 0.6 ms collecting about 10,000 unimported spans, 10 ms finding
  the unpopulated ones and 1.6 ms importing the roughly 1,000 newly populated
  pages.
- Inside the 10 ms: 4.8 ms of SEEK_DATA queries (one per span, about 0.48 us
  each), 1.4 ms of view lookups, and 3.5 ms re-sorting the index of 26,000
  guest views. The guest maps and unmaps views every frame, so the index was
  stale at every sweep.
- The index now stays sorted through every insertion and removal. Equal
  addresses keep insertion order, as the stable rebuild did. A temporary
  build compared the incremental index with a full stable rebuild at 1,000
  sweeps and found zero mismatches.
- Measured on the same route: the beat 'em up's late window went from
  10.4 fps (p50 101 ms) to 10.7 fps (p50 91 ms), and residency fell from 14%
  to 11%. The racing title is unchanged. The Unity fishing title was
  measured in gameplay (held-cross route) only with this change built, at
  about 4.7-5.0 fps; there is no before/after pair for it.
- Open: the remaining sweep cost is one SEEK_DATA per unpopulated span. That
  title is latency-bound: guest, command processor and GPU each use about a
  third of the frame, one after another. Rendering at a fixed 1280x720
  extent gave the same frame rate and the same GPU engine occupancy.

## Per-draw vertex-stream reader scan (2026-10-11)

- Timers around each part of the draw state setup on the racing title
  (discrete device, race scene) put about 65 us of every draw into one
  check: whether a vertex-stream SSBO keeps a reader after the generator
  rewrites format loads into fetches. Each draw repeated the full symbolic
  fetch detection over the linked program and named every instruction
  through its enum string. That was about 36% of the command-processor
  thread.
- The detection depends only on the immutable program code and the two
  fetch-table registers. It now runs once per cached vertex program and
  register pair, and keeps each fetch candidate with its attribute semantic.
  Each draw resolves only those semantics against its own input resources,
  so the verdict stays per draw.
- Equivalence: a temporary build computed both verdicts on every draw:
  376,832 draws on the racing title, 114,688 on the Unity fishing title
  (its autosave notice, before gameplay) and 16,384 on the beat 'em up, with
  zero mismatches.
- Measured on the same route against two baseline runs: the race window
  rose from 45-46 to 70 fps (p95 frame time 91-101 ms to 60 ms), and the
  three earlier windows rose 27-60%. Captures of the race scene are
  unchanged.
- Remaining per-draw costs from the same timers: pixel input info and probe
  validation (25-40 us per draw on the racing title) and guest device-address
  read preparation, which costs about 1.4 ms per draw on the beat 'em up and
  is its dominant cost.

## Guest physical memory on host-pointer-restricted drivers (2026-10-11)

- The integrated RADV device stopped every title that dereferences guest
  pointers: importing the shared direct-memory alias returned
  `VK_ERROR_INVALID_EXTERNAL_HANDLE`. A standalone probe on the same host
  shows that the amdgpu driver imports only private anonymous host pointers
  (shared anonymous, shared memfd and private memfd mappings are refused),
  while the discrete device accepts all four. Guest physical memory is a
  shared memfd, so the capability check at device creation was not enough.
- At the first physical import, one shared scratch page decides the import
  path for the device lifetime. If the device refuses the host pointer,
  physical ranges are exported from the backing as dma-bufs through
  `/dev/udmabuf` and imported with `VK_EXT_external_memory_dma_buf`. The
  backing memfd is now sealed against shrinking, which udmabuf requires;
  punch-hole discards are unaffected. Devices that accept the host pointer
  keep the previous path unchanged.
- The probe verified GPU writes visible through the CPU mapping and CPU writes
  read by the GPU on both devices. udmabuf needs read-write access to
  `/dev/udmabuf` (a seat ACL on the reference host) and limits one export to
  `size_limit_mb` (64 MiB by default, equal to the import chunk bound). When
  neither path works, the run reports it once and still stops on the existing
  strict refusal.
- Verified on the integrated device: the roguelike, the watercolour
  platformer, the beat 'em up, the Unity fishing title, the zoo title, the
  insect platformer, the pixel-art well title, the racing title, the dream
  platformer, the fighting title and the 2D ninja title run their bounded
  routes with captures. The tower-defence title loses the device on a GPUVM
  read fault from scalar loads (`SQC`, permission fault) after about 100 s;
  open. The discrete device keeps its reference results on the roguelike,
  the watercolour platformer, the ninja title and the tower-defence title.

## ATRAC9 decoder checkpoint (2026-10-11)

- ATRAC9 superframes decode through the bundled LibAtrac9 instead of FFmpeg.
  FFmpeg's decoder rejects valid superframes whose baseline-relative scale
  factors wrap past 31; two titles stopped on that strict AJM rejection, and
  both now reach gameplay with audio. Inputs are copied into a zero-padded
  buffer, frame consumption is bounded by the superframe, and a failed frame
  restarts the stream.
- `SetGaplessDecode` with reset one is admitted on an ATRAC9 instance that
  already decoded: it restarts the priming trim and the finite output limit.
  A title reconfigures decoded instances that way, always with no pending PCM
  in the observed run. Reset zero after a decode, an unlimited total, prior
  skipped frames and the same reset on Opus instances are still refused.

## Contract-closure checkpoint (2026-10-10)

These are working-tree results at translator129, not a compatibility claim or
validation of every later edit. The latest focused audio checkpoint ran 101
cases: 100 passed and the no-FFmpeg admission case skipped because this host
has the backend. The full CPU suite ran 2,357 cases: 2,352 passed, with five
documented platform/environment skips and no failures. Strict emulator
boundaries and all 13 graphics-table provenance checks passed. The Vulkan
validation layer was confirmed at instance and device creation in the suite,
with no matching validation errors. Temporary, default-off investigation
instrumentation remains in this build; it is not a final clean-build result.
An earlier scalar native integration passed 81 numerical cases, including 12
signed 64-bit bitfield cases, on the available Intel device. AMD, NVIDIA,
Windows, the pinned Nix environment and live CI were not exercised.

- The optional raw shader dump now owns the same immutable words used by the
  parser, has a bounded registered extent and excludes unsupported fused or
  truncated forms. The exact four-byte extent and adjacent-byte canary fixture
  passes; no fresh guest-memory read is used to produce the raw dump.
- A missing-heap optional alias query returns an empty result before indexing
  the heap container. Its public query fixture passes. This does not admit
  resource creation from unregistered memory or qualify every alias consumer.
- Two native reader-lifetime fixtures first reproduced a tracked snapshot
  changing after recording or becoming refreshable while a queued reader was
  pending. Both establish a nonempty table and a successful initial device
  load; the pending fixture uses an enabled timeline semaphore. Reader-aware
  preparation now defers changed snapshots, retains the latest reader per
  queue, and acknowledges exact submission completion after publication.
  Draw and dispatch retries wait outside recording locks and prepare against
  the current command buffer. A further native fixture reproduced unbounded
  retired-table growth while a reader remained pending. Retired snapshots now
  have a 32-table cap; a full reader-bearing set defers preparation rather than
  invalidating its contents. The 12-case address suite passes. A second guard
  at the actual refresh point handles dirty writes after the initial preflight;
  that exact interleaving lacks a
  deterministic fixture. Independent source review found no supported reader
  lifetime defect. Native fixtures do not yet exercise production command-
  processor rotation and retry; fresh guest regression remains pending. Clean
  reader-bearing preparations scan tracked chunks twice, an unmeasured cost.
  No workload corruption or performance cause has been demonstrated.
- Direct ATRAC9 initialization, decoding and reset retain per-instance decoder
  state and stage guest writes behind mapping-identity validation. The positive
  synthetic fixture has independently decoded, nonzero PCM. Reset retention
  and the result counter remain bounded implementation qualifications; no
  broader guest decoder contract or real-title audio acceptance is claimed.
  The live decoder budget includes committed and staged replacements before
  opening another decoder. Full-budget rejection and raw batch-queue error
  clearing pass their atomic-publication fixtures.
- Direct mono/stereo Opus split decoding now retains decoder state, snapshots
  descriptor arrays, validates complete length-prefixed packet records, admits
  whole packet records, scatters actual PCM bytes and
  publishes results behind mapping-identity validation. Synthetic numerical,
  reset, partial-progress, descriptor-lifetime and malformed-input cases pass.
  A private trace ties the queued job to its result argument. Static analysis
  subsequently establishes that the factory publishes the same live state
  object to both the submission registry and the consumer's owner field. The
  submission loop passes that object to the enqueue path. The unrelated outer
  readiness callback receives a different object and is not result evidence.
  The cumulative counter's frame units remain an implementation qualification,
  not demonstrated hardware equivalence.
  A fresh strict guest run still stopped after an autosave
  notice, before a confirmed menu. A bounded debugger capture identifies the
  first rejected operation as `SetGaplessDecode` in the queued-job pre-scan,
  before any initialization or decode in that six-operation batch. The batch
  also requests `SetResampleParametersEx` and `GetResampleInfo`; captured rate
  arguments are one, zero increment and zero flags. The same-object consumer
  reads a float at the resample result's offset eight and a signed count at
  offset twelve, clamping negative counts to zero before sample accounting.
  These accesses establish a result prefix, not the full output extent or the
  semantics of other rate profiles. The admitted initial gapless profile now
  removes priming frames once and caps the finite decoded output across calls.
  Neutral resampling requires explicit configuration, and its info query stages
  only the known 16-byte prefix behind the same mapping-identity checks. Clear
  and initialization reset both qualifications. Numerical split-call trimming,
  exact-prefix/tail preservation and unsupported-profile atomicity cases pass.
  The updated focused audio suites ran 105 cases: 104 passed and the no-backend
  admission case skipped on this FFmpeg-enabled host. A fresh strict run then
  reached a visually inspected new-game menu. One consumed input edge progressed
  to another strict `SetResampleParametersEx` rejection. An entry-point capture
  shows ratio one and zero increment with flag bit zero set, on another newly
  initialized and cleared Opus instance. The guest's producer sets this bit at
  initialization and clears it after successful submission. The neutral profile
  now admits that marker only in the fresh initialize-then-clear window, with no
  prior resample configuration or decode. Configuration or decode consumes the
  window; later clears cannot reopen it without another initialization. Positive
  numerical cases cover both flag values, and unsupported sequences preserve
  output canaries. The focused audio suites ran 106 cases: 105 passed and the
  no-backend admission case skipped on this FFmpeg-enabled host. Broader flag,
  rate-change and reset semantics remain unqualified. A fresh strict run reached
  the same new-game menu and progressed after input beyond the former marker
  rejection. During the following video-opening sequence it rejected an Opus
  input that did not parse as complete U16LE packet records. Capturing the input
  boundary and descriptor contents is the next audio frontier; gameplay and
  audible-output acceptance remain open.
  A later transaction-confirmed observation records a zero-input-consumption,
  zero-output result followed by reuse of the same input address with a changed
  head and preserved overlapping tail. This excludes a claim that the earlier
  planned cursor alone proves guest consumption; the native writer and result
  consumer remain unobserved. Opus split decoding now drains retained PCM first,
  admits a complete packet even when only part of its decoded PCM fits, and
  retains at most one packet's permitted tail. Preflight simulates pending
  frames and gapless state in job order, including Initialize and Clear; runtime
  checks its result against that plan. The cumulative counter still counts
  delivered per-channel frames. Numerical cases cover exact PCM across partial
  output and an input-free drain, scatter boundaries, priming and finite output
  limits, and same-batch Clear ordering. Independent clean-build validation ran
  106 focused audio cases: 105 passed and the no-backend admission case skipped.
  Strict emulator boundaries and all 13 graphics-table checks passed. One fresh
  strict run animated the opening for six minutes and consumed one input edge;
  a repeat on the same binary again rejected an incomplete length-prefixed
  packet stream before input. The partial-PCM defect is covered, but the
  intermittent guest input-boundary failure is not closed. Counter equivalence,
  audible output and gameplay remain unverified. The existing decoder-state
  mutation before guest-write commit also remains a transaction qualification.
  A later bounded observation localizes a failing input's lifetime: the complete
  enqueue-time snapshot contains one valid length-prefixed packet, but the same
  descriptor ranges contain a changed head at batch-start preflight. The output
  and result ranges are separate from that input. The instance still has pending
  PCM and remains below its finite output limit, excluding completion at that
  limit for this occurrence. Static consumer dataflow independently shows that
  result offset eight advances a bounded input cursor in bytes, and offset
  sixteen participates in cumulative output accounting. The ordinary native
  producer appends at the ring tail; a separate transition path can reset the
  cursor without clearing occupancy. Neither path has been observed writing the
  changed interval yet. A subsequent bounded ring observation found unchanged
  input through successful submissions, with cursor advances matching committed
  consumed bytes. In a later failing sequence, the first batch-start rejection
  was an ordinary invalid-parameter return while the input still contained a
  complete packet. Repeated failed starts retained queued jobs; later enqueues
  hit the resource limit, and a retained job then failed packet validation after
  its input storage was reused. A focused follow-up identified that first return
  as exhaustion of the host transaction's 16-range limit when adding the batch
  error range. The prior ranges passed extent, non-overlap and mapping-snapshot
  validation. This demonstrates an internal batch-capacity defect; it does not
  establish the failed-batch disposal contract or justify taking a payload
  snapshot earlier. The transaction now accepts up to 1,024 ranges under one
  mapping lock, while AJM independently bounds a complete batch to 546 plans:
  32 jobs with at most 16 output descriptors and one result each, plus the batch
  error and identifier. Per-range byte and mapping-segment limits are unchanged.
  Stable leases cover both whole-batch preflight and publication; ranges are
  never committed in chunks. The old capacity reproduced failures in a
  1,024-range transaction fixture and an 18-range audio batch. With the repair,
  163 focused cases ran: 159 passed and four backend/platform cases skipped.
  The late read-only-range fixtures preserve all earlier output canaries, and
  successful audio publication matches independently decoded PCM. A further
  focused run passes the maximum 546-plan audio batch and verifies that retrying
  the same queued batch after a late read-only identifier failure preserves
  decoder progress and produces the expected PCM, counters and canaries. Strict
  emulator boundaries and all 13 graphics-table checks passed. Independent
  source review found no material capacity defect. A fresh strict run on the
  clean repaired build reached a later unsupported `SetResampleParametersEx`
  request. A bounded follow-up captures ratio one, zero increment and flag two
  on an already configured decoder near its finite output limit, with pending
  PCM still present. Static native caller dataflow derives flag two from a
  source-record bit, permits an empty-input decode when it is set, and prevents
  fetching a new source block at that boundary. A bounded opt-in experiment
  preserves pending decoder PCM across this neutral-rate marker. Two finite
  streams then publish partial output across successive batches, consume an
  additional complete record where needed, and reach their configured output
  limits with no pending decoder PCM. Separate resample-info counts remain
  zero. The marker therefore does not prove that source input is empty, and
  decoder-held PCM must not be conflated with resampler-held samples. A repeat
  captures the next rejected setter before publication: a constant ratio of
  approximately 0.91565, zero increment and zero flags on a freshly cleared
  stereo Opus instance. The experiment's setter budget was not exhausted.
  Native producer dataflow budgets source frames as the ceiling of requested
  output frames times the larger of the current and target ratios. It therefore
  supports source-step ratio direction, rather than treating the request as
  neutral. Stateful non-unit resampling and its source/output accounting remain
  unimplemented. The experiment and its temporary test modes have been retired;
  the restored source and rebuilt executables match the clean capacity repair.
  The experiment is not a production admission or native-equivalence claim;
  consumer completion, input lifetime, audio output, and shared-title acceptance
  remain open. Executable validation is Linux-only.
  Unsupported-operation failures now reach the existing operation-specific
  diagnostic instead of an earlier generic unimplemented assertion.
- AudioOut2 currently snapshots a non-main port's PCM but omits it during
  context submission, leaving that PCM unconsumed. This is an identified host
  routing gap, not yet a verified explanation of a particular title's audio.
  Object type and attribute contracts, spatial mixing, rate alignment and
  consumption require native evidence before this route can be admitted.
  Object routing does not establish streaming append semantics. A bounded native
  argument capture now records an eight-channel float main port at 48 kHz with
  a 512-frame grain. Its attribute list contains the PCM pointer and eight
  float gains; the current one-entry admission rejects this two-entry list.
  Mono object ports also receive PCM, gain and four-byte attributes numbered
  five or eight. Their routing and metadata semantics remain unqualified.
  Two fresh strict shared-audio runs on the clean capacity repair stop in
  `SetGaplessDecode`. One request is now captured at both enqueue and rejection:
  initialized ATRAC9, instance flags 0x401, reset one, finite total 488448,
  priming 256 and zero prior-skipped frames. The Opus-only admission rejects it
  before parsing the trimming fields. A private codec-independent candidate is
  prepared but has not been applied, compiled or behaviorally validated. The
  second title's debugger stopped at a guest memory fault before audio; that
  stop does not establish a fatal emulator fault or its gapless profile.
- Direct pixel-resource and geometry-state packets now interpret the supplied
  count as values only, consistently with the outer parser. Focused packet
  cases pass. Pixel export analysis recognizes a wave32 EXEC-low clear before
  a null final color export and invalidates depth coverage proof on EXEC
  restoration. Waterfall analysis accounts for EXEC-high writes and distinguishes
  relative-source from relative-destination moves. Wide scalar buffer loads
  include the signed immediate offset with modular address arithmetic. Focused
  numerical/analysis regressions reproduced the affected behavior before the
  fixes and pass afterward. None establishes the cause of the menu glyph fault.

The remaining menu glyph investigation has a narrower verified frontier. The
affected draw samples a single-channel atlas whose entire CPU upload backing
contains `0xcd`; a valid live shader probe independently samples alpha
`205/255`. This explains solid glyph rectangles for that occurrence. A complete
retained tracked-write history has no overlapping DMA or immediate-write entry,
and the recorded owner is a CPU-upload texture. These observations do not cover
untracked native CPU stores or every possible GPU-only alias. A bounded hardware
access watch now links a verified native `0xcd` fill to a
CPU layout/scatter routine: its source load touches the watched filled range,
and its destination base matches the subsequently bound single-channel atlas.
The decoded load/store sequence confirms that sampled source-to-writer path,
not a complete whole-atlas write history. The earlier indirect content-preparation
method now resolves to an internal command-stream producer. Its live source is
a separate, entirely zero-filled scratch buffer; the observed receiver state
selects the stream path. A separate CPU-descriptor update is gated off in that
entry snapshot. The stream consumer, completed upload and latest texture owner
remain unresolved; the return probe did not complete, so no whole-update result
is inferred. HLE-only memory traces cannot exclude native guest writers because
exported guest symbols may take precedence. An earlier image-copy diagnostic
lacked transfer-source usage
and is excluded from evidence. One observed black transition remains intermittent.
A fresh strict run retained the colored menu through multiple no-input captures
and reached another visible panel after a bounded input hold. The glyph blocks
persisted in both states. This does not establish that the black transition is
fixed or that every input route is qualified. A later bounded command probe
observed the filled-source access but no command-producer entry. Its
thread-restricted breakpoint was removed during shutdown, and the capture
gate did not open. A process-wide follow-up accepted the producer on that
same thread, but its child-method entry probe did not fire. Neither run
demonstrates premature guest-thread exit or completed command publication;
the actual indirect parent call and its return need observation.
A further guarded probe confirms the parent call's register-derived target and
arms its thunk entry, but neither the thunk nor the child entry is observed
before bounded teardown. The later filled-source access still reads unchanged
bytes. No command-publication witness or qualifying capture is present, and
the debugger's client exit cannot qualify the unknown inferior termination.
Repeating an unobserved entry probe is not evidence of a guest-thread failure;
the next experiment must observe the call's actual next instruction directly.

One strict performance investigation stalled after two presents, with no
menu capture and no reported strict-breaker event. Its snapshots show completed
initial graphics work and no pending device-address preparation. A repeat
with temporary traces disabled advanced to an in-world scene, including one
unreadable dialogue panel, without a captured main menu. Neither run sent
runner input; effective physical or keyboard input was not observed. This
single pair does not establish that tracing caused the stall. A fresh
shader-performance-configured run reached a visually inspected menu
after an explicit bounded hold on the initial confirmation screen. Its stable
20.035-second window produced 96 presents (4.792 per second), below the required
threshold. It compiled no shaders or pipelines in that window. Draw state setup
and resource binding remained substantial CPU stages; their nested counters
cannot establish exclusive costs. The earlier below-threshold menu sample used
a different dirty binary and shader setting, so the small rate difference is not
a controlled improvement result. A separate host-sampling attempt stopped at two
presents before any menu or input. The profiler reports conflicting signal/timer
configuration, so its timing attribution is not accepted as a menu measurement.
Its samples nevertheless identify event-flag waits and condition-variable
broadcasts as a bounded investigation lead. A focused idle-waiter reproduction
confirmed that broadcasts after wait returns let unmatched waiters wake each
other without a guest state change. Rebuilding both source versions for the
same isolated fixture measured 537.518 ms of aggregate process CPU in a 250 ms
window before the change and 0.123 ms afterward. Wait returns now notify only
when cancellation drains the last sleeping waiter; call completion notifies
only when deletion drains the last active call. Explicit Set and cancellation
and deletion state-change broadcasts remain intact. The lifetime suite passed
eight cases with one unavailable native-busy fixture skip. This proves the
isolated wake-storm correction, not a menu-rate improvement or the cause of
every startup stall. A subsequent strict, visually reviewed menu window recorded
121 presents in 20.034 seconds (6.040 per second), still below the threshold.
The reset-bounded counters recorded 128,656 draws, 5.382 seconds of state setup
and 8.077 seconds of resource binding. Binding includes 2.888 seconds of storage
preparation and 2.670 seconds of texture preparation; these nested measurements
must not be added to their parent. The different binaries and independent runs
do not isolate the cause of the rate difference. Completed multi-workload
acceptance remains open.

## Unverified ISA leads from a fork comparison (2026-10-24)

- **Context.** A comparison against a derivative tree surfaced four general
  instruction contracts that our decoder still refuses. They are secondary
  implementation leads to verify against the published ISA and a live trace,
  not evidence-backed contracts, and none is the current platformer blocker.
  - `ds_cmpst_rtn_b32` (opcode 0x30): returns the pre-compare value and stores
    only on match.
  - 64-bit returning LDS forms (`ds_min_rtn_u64`, `ds_max_rtn_u64`,
    `ds_cmpst_rtn_b64`, opcodes around 0x68-0x70), including the 64-bit source
    width.
  - D16 XY/XYZ formatted buffer loads and stores (MUBUF forms 0x80-0x87).
  - Raw D16 depth bits through integer image loads (an integer view over a live
    depth target), which matches the open defect recorded for integer T# over
    depth binds.
  The same review confirmed that no existing derivative implements the
  level-aware linear R32F composite seed this title's tutorial needs; the
  mixed-view storage alias remains a local design task.
- **Lineage.** The reviewed derivative tree belongs to an unrelated project
  lineage: it uses different top-level paths (`src/graphics`, `src/kernel`) and
  shares no commit with our repository, so merging it is neither possible nor
  appropriate. Its synchronisations also mention two split-wave leads worth
  verifying later: sharing SMEM load results across emulated wave64 halves and
  allocating split-wave dispatcher spill IDs in program order. Both overlap
  files we own; treat them as leads, never as patches.

## EVENT_WRITE 0x38 packet form disagrees with its test (2026-10-27, open)

- **Observed.** `KytyGraphicsDiagnosticsIntegration.SerializationAndBounds`
  and `.EventWrite` fail on the current tree at "unsupported addressed event
  follows the ordinary packet" (`VerifyEventWritePacketContract`,
  `source/integration_test/src/GraphicsDiagnosticsIntegration.cpp`). The test
  expects event type 0x38 with an address to keep the two-dword form, as
  the addressed occlusion record in the graphics handoff states.
- **Code.** `GraphicsDcbEventWrite` and `GraphicsDcbEventWriteGetSize`
  (`source/emulator/src/Graphics/Graphics.cpp`) treat
  `(event_type & 0xfe) == 0x38`, that is 0x38 and 0x39, as addressed.
  `GetSize` came with the import closure in febdc198. The encoder predicate
  was aligned to it in the merge 3868181f, without new evidence for 0x38
  and without updating the test. The command processor publishes counters
  only for 0x39, so a four-dword 0x38 packet is parsed and its address
  ignored.
- **Why it is not simply reverted.** The guest reserves command space from
  `GetSize`; the encoder and `GetSize` must agree. Reverting only the
  encoder would leave reserved words unwritten.
- **Direction.** Find whether a title calls the size query or the writer
  with 0x38 and an address (a bounded trace of both entry points), and what
  the guest expects in the reserved words. Then make the encoder, `GetSize`
  and the test follow that evidence together.

## Wide formatting consumes the caller's va_list (2026-10-27, fixed)

- **Observed.** In bounded 120 s strict runs, `PPSA03969 - F.I.S.T.: Forged
  In Shadow Torch` and `PPSA09809 - OCTOPATH TRAVELER II` crashed at boot
  (exit 139, no present) on this branch. Main (cd7f8f50) reached 664 and 4451
  presents on the same host. gdb placed the fault in the `%s` conversion of
  `FormatWide` under `vswprintf`, which dereferenced 0xf00 (3840, an integer
  argument already consumed by the previous call) as a string pointer.
- **Cause.** 63ccc027 made the narrow and wide formatters work from a copy of
  the caller's va_list. These titles format one va_list in successive
  `vswprintf` calls, each continuing after the arguments the previous call
  consumed, so with the copy every call restarted at the first argument. The
  wide engine delegates each numeric conversion to the narrow engine, so that
  path copied as well.
- **Fix.** `FormatWide` and its numeric conversions now consume the caller's
  list. The narrow `vsnprintf`/`vprintf` entries keep formatting from a copy, as
  63ccc027 introduced. `EmulatorLibcCxxLocale.VswprintfConsumesTheCallersArguments`
  covers two successive calls on one list.
- **Verified.** Strict 120 s runs: PPSA03969 reaches 664 presents and stops at
  the same `SLoadDwordx4` shader-emitter refusal as main; PPSA09809 runs the
  whole window (4350 presents). Unit tests 2653/2653 and the repository gates
  pass.
- **Open.** The narrow copy still has no recorded guest trace; it should be
  confirmed or replaced by the same successive-call evidence.

## Strict sweep against main (2026-10-27)

All 23 titles of the strict `games-matrix` sweep behave as on main. The
titles the matrix skips were run directly for 120 s on main, on this branch
before the day's graphics commits (14a95c57) and on its head; base and head
matched on all of them. Failures shared with main, not caused by this branch:

- `PPSA02070 - Don't Starve Together: Console Edition` and `PPSA17221 -
  Minecraft` stop before the first present at "Render resolution plan
  unsupported ... mismatched_host_extent" on the depth-only path of
  `GraphicsRenderAttachments.cpp`.
- PPSA07393 crashes at boot (exit 139) on main and on this branch.
- PPSA01341 reaches 2 presents on base and head; main was not run.

## Intermittent guest write fault at boot (2026-10-27, open)

- **Observed.** `PPSA03969 - F.I.S.T.: Forged In Shadow Torch` sometimes
  exits with 139 before or soon after its first present in bounded 120 s
  strict runs (Intel Arc A770, xe). The same binary otherwise reaches 664
  presents and the known `SLoadDwordx4` shader-emitter refusal. Counts on
  the same host and day: branch head e712b190 crashed in 5 of 7 runs, its
  parent 66bee914 in 1 of 6, and the head without 46156a93 in 2 of 4. The
  crashes came in streaks: the last four runs, alternating head and parent,
  all passed. The strict `games-matrix` sweep reported this as
  `host_crash` at 17 presents. It is not a regression of the branch.
- **Fault.** A guest thread in a bulk-write loop (destination register at the
  start of a 208 MiB block, end register 0xd000000 bytes further) takes
  SIGSEGV with `si_code` 2 (SEGV_ACCERR) on its first page. The page is
  mapped but write-protected. Under gdb, with SIGSEGV passed to the
  emulator's handler, the run completed normally, so most such faults are
  claimed write watches; the fatal one is a protected page that the
  handler (`source/lib/Core/src/VirtualMemory.cpp`, the POSIX
  `sigaction(SIGSEGV)` path) does not claim.
- **Excluded.** The tile-mode redescription of 46156a93: an env-gated trace
  in both changed predicates never fired before the crash.
- **Direction.** Log, for the unclaimed fault, the page's protection and
  owner (GPU write watch, demand range, guest mapping) as the handler sees
  it. The streaks suggest a race between a watch being installed or
  released and the guest write, rather than a wrong mapping.

## Host disk writes while a title runs (2026-10-28)

- **Observed.** Intel A770 host, 31 GiB RAM, 10 GiB zram plus a 24 GiB swap
  file on the system disk, `vm.swappiness=180`. During a 206 s strict run of
  `PPSA21567 - Astro Bot` the system disk received 1.7 GB of writes and the
  kernel swapped out 2.0 GB; the emulator process itself wrote about 105 MB
  (`/proc/<pid>/io`). Swap is the writer, driven by host memory pressure.
- **Cache files.** The Vulkan pipeline cache was one file per device shared by
  every title. It had reached 133 MB, just under its 128 MiB cap, so it was
  read whole at each boot and every save failed. Killed writers had also left
  43 temporary files (`<file>.<pid>.<seq>.tmp`, 366 MB in the cache root) that
  nothing removed.
  - Fixed: one pipeline cache file per title, device, driver and translator
    version; replaced files of the same device are removed at load; temporary
    files whose writer exited are removed from the pipeline cache root, the
    SPIR-V cache and the compute recipe stores. Verified live: the orphans and
    the stale shared files were removed and the per-title file was created at
    boot (46 MB after two runs). Focused test
    `EmulatorAtomicFile.RemovesOnlyTemporariesOfExitedWriters`.
- **Excluded: smaller physical import blocks.** Physical imports pin whole
  2 MiB blocks through udmabuf, and pinning populates every page of the block.
  A temporary probe counted 2.9 GB of 7.4 GB pinned pages that the guest had
  not written before the pin. A 64 KiB block cut that to 0.19 GB at 206 s,
  but made 5.5 times more window imports, and two 340 s runs never reached
  the dunes (CP about 600 us/draw from the first measured window, against
  225-272 us/draw with 2 MiB blocks). The second run kept the emulator out of
  swap, and its shared guest memory still peaked at 7.8 GB, the same as with
  2 MiB blocks: the guest writes those pages later anyway. Smaller blocks cost
  CP time and do not lower the peak.
- **Runs out of swap.** A bounded run inside a user scope with
  `MemorySwapMax=0` (no root needed) kept the emulator's memory out of swap;
  the system disk received 1.2 GB of writes in 340 s against 3.1 GB without
  it, the rest being other processes swapped out by the host.

## Reimplemented feature leads: landed, refused and excluded (2026-10-29)

- **Context.** A review of another project's change list gave a set of leads.
  Each one was checked against the local RDNA2 ISA, our code and the published
  contracts before it was reimplemented. The leads that landed are on
  `agent/astro-split-wave64`:
  - device-side `DISPATCH_INDIRECT` (0a7dc5b29, b24ae77ab);
  - LDS compare-and-store `DS_CMPST_B32` and `DS_CMPST_RTN_B32` (6f4d6c367);
  - `fsync`/`fdatasync` that flush, plus vectored write and path truncate
    (fa392a6a0). `fsync` on fd 0-2 or a socket now returns EINVAL, and on an
    unknown fd EBADF. A save-writing title has not been run against this yet;
  - GLOBAL byte loads into the high half of a VGPR (ab512e40d);
  - AND and integer min/max whole-wave reductions (12325b8be);
  - compute `S_BARRIER` that also orders storage writes (c5a580803). Strict
    340 s dune A/B on the Intel A770, 60 fps cap, same save state (gw99 with it,
    gw100 without): frame rate matched window by window (for example 13.65 vs
    11.06, 16.22 vs 17.69 fps), and GPU time per presented frame was 42.3 vs
    41.7 ms over the 60-210 s windows. No measurable cost. The run without
    the change lost the device (`vkWaitForFences` -4) at frame 3364. That fits
    the intermittent device losses already seen in earlier dune runs; one loss
    does not show that the barrier causes or prevents them. Not a measurement
    of the change (found later the same day): both arms ran translator version
    184 against the shared module store, so each loaded modules the other arm
    or a pre-release build had written (stale-module record in
    `docs/titles/robot-platformer.md`).
- **Refused explicitly (not implemented).**
  - `GLOBAL_LOAD_SHORT_D16_HI`. At an odd address its result depends on
    `SH_MEM_CONFIG.alignment_mode` (ISA section 8.1.7), and the ISA gives no
    result for that case. We don't model that register.
  - `V_INTERP_P1LL_F16` and `V_INTERP_P2_F16` (VOP3 0x342, 0x35a). Nothing we
    have documents the packed f16 parameter layout, how the PARAM export is
    compressed or where the accumulator comes from. Only the decode is known:
    the attribute word is SRC0 bit 8 and `op_sel[3]` selects the destination
    half.
  - `SPI_SHADER_PGM_RSRC1_LS`/`RSRC2_LS` (0x14A, 0x14B) and the
    `VGT_SHADER_STAGES_EN` LS field. No local GFX10 source documents their
    fields.
  - Loading an application PRX from `sceSysmodule`. No local source backs a
    table mapping module IDs to files.
- **Excluded.**
  - GPU timestamps from host queries. The end-of-pipe clock write already reads
    the clock when the fence completes. The clock rate is a separate defect,
    recorded in `docs/titles/robot-platformer.md` (the Gen5 title converts
    intervals at 100 MHz while Kyty wrote a 1 GHz counter). An earlier version
    of this entry said that defect was not recorded; that was wrong.
    `S_MEMREALTIME` is documented only as "constant frequency".
  - Host occlusion queries. The guest counter contract is only partly
    evidenced, and the lead itself was withdrawn without a stated reason.
  - P010 video output. `Videodec2` accepts only AVC and HEVC
    (`LibVideodec2.cpp`), and no 10-bit output contract is known.
  - DCC clears over several mips. Multi-mip images are deliberately excluded
    from DCC clears, and no layout evidence exists.
  - HTILE clears only for real metadata. The rule could not be tied to
    evidence, so the size-keyed variant was dropped.
  - Returning freed memory to the host. This is already implemented:
    `fallocate` `PUNCH_HOLE` through `sys_virtual_discard_shared_backing_range`,
    and flexible memory is released by `munmap`. Gap: discard is a no-op on
    Windows.
- **Defects found, not fixed.**
  - GLOBAL dword loads don't clear address bits [1:0]
    (`EmitGlobalLoadAddress` in `ShaderSpirvBuffer.cpp`, and
    `Spirv::EmitGuestLoad` in `ShaderSpirvGuestAddress.cpp`). Under the DWORD
    alignment modes the hardware ignores those bits. A misaligned
    `global_load_dword` therefore reads different bytes on the host. Direction:
    get the alignment mode a title runs with (a trace of `SH_MEM_CONFIG`), then
    mask or refuse to match it.
  - GLOBAL dword loads and the MUBUF loads are not gated by EXEC
    (`ShaderSpirvBuffer.cpp`, the `TODO() check EXEC` notes in the buffer-load
    lowerings). An inactive lane still reads memory and overwrites its
    destination VGPR. The new byte loads are gated. Direction: gate the access
    and the store with the predicate the store lowerings already use.
  - `GraphicsGetTheTessellationFactorRingBufferBaseAddress`
    (`source/emulator/src/Graphics/Graphics.cpp`) frees the 128 KiB ring it
    re-maps before returning its address, and only logs a failed
    `AllocFixed`. A guest that writes the ring writes unmapped memory.
    Tessellation itself is not translated (`docs/bringup/tessellation-design.md`).
    Direction: keep the mapping for the process lifetime and fail explicitly
    when it cannot be made.

## Intermittent boot crashes on a NULL guest pointer (2026-10-31)

Open defect, seen on the clean tree of commit `38d8a8e53`. Host: Intel Arc A770, ANV 26.2.5, xe, kernel 7.2.11.

- `PPSA03969 - F.I.S.T.: Forged In Shadow Torch`: `PthreadMutexLock(0x58)` called from guest code that receives
  a NULL object. Clean binary 2 of 9 short runs, translator 193 binary 3 of 9. The same pair of binaries also
  stops in some runs on the refused `SLoadDwordx4` of a stage 2 program at `pc=4` (`shader emitter missing`).
- `PPSA03355 - Hades`: a guest row copy writes to a NULL base (`memcpy` to offset `0x1f80`). Crashed with the
  mask fold disabled and passed with it enabled, so the fold is not its cause.
- `PPSA09809 - OCTOPATH TRAVELER II`: exit 139 with 2 to 15 presents under `games-matrix`. Clean binary 2 of 4,
  translator 193 binary 0 of 4 after 2 of 2 in full matrices.

Three full matrices before 2026-10-31 11:07 UTC did not show these; the three after it show them at varying
rates. No graphics or kernel package changed in between; the only package operation removed the container
runtime and its dependencies. Not checked: whether the removal or a host state change matters, and which guest
allocation or query returns NULL. Suggested direction: trace failed memory and network query results on the
F.I.S.T. boot path, whose crash stack is stable from run to run.

F.I.S.T. trace: the mutex address `0x58` comes from guest `lea 0x58(%rsi),%r14`, where `rsi` is the result of a guest
weak object pointer lookup (index and serial checked against the object array), called without a null check. The lookup
returned NULL on a stale or flagged object, so the failure here is a guest object lifetime race and not a failed
allocation. What shifts its timing was not found.

Cause narrowed (2026-11-02, gdb trap on the NULL mutex address, 2 of 17 short tries): the crashing thread is the audio
render thread, on the first process call of a submix effect, whose setup resolves its preset through the weak pointer
without a null check. At the trap the object is valid and carries no flag. Sampling the object's array entry from a parent
process shows `Unreachable` set for only 1.5 to 7.5 ms per collection, the first collection at about 8 s of boot. The heap
block of the effect is allocated within tens of milliseconds of that collection, so its first process call lands near the
window with a probability close to window / audio period. No emulator contract is involved in the weak pointer: flags and
serial match guest writes. The race is in the guest and its rate depends on when the effect is created relative to the
first collection. No general fix is available; patching the read or delaying a thread would be a title hack. A retry of
the run passes.

Games matrix on `74552a64a` with LTO (2026-11-01, strict, 60 fps cap, same host): 25 interactive, 2 host crashes,
1 controlled timeout, 5 invalid fixtures. `PPSA03969 - F.I.S.T.: Forged In Shadow Torch` crashed with exit 139 after
27 presents, the intermittent crash recorded above. `PPSA07393` crashed as it did in the 2026-10-29 baseline, and
`PPSA01341` is still slow to present (2 presents). Four invalid fixtures are the former launch failures, now labelled by
the missing metadata; the fifth is a folder of patch files that holds no title. No other case changed.

## Wide-string and strlcpy exports bound with the wrong contract (2026-10-31, fixed)

`PPSA02929 - Dreaming Sarah` showed `■Ne    gam` on its first menu frame and kept it until the
selection changed. The guest vertex buffer already held empty glyph quads with the fallback advance,
so the host draw path was excluded. A live memory scan found vector elements with size 5 and text
`*Ne`, and a hardware watchpoint caught the writer: guest vector relocation calling the import
`Noj9PsJrsa8` with `size + 1` code units.

That NID hashes to `wmemmove`, but it was bound to the byte `memcpy` after an earlier guess from a
call site. A hash audit of `LIB_FUNC` entries against host libc, libm and libstdc++ exports plus a
wide-string name list found two more with the wrong contract: `fnUEjBCNRVU` (`wmemchr`, bound to
`memchr`) and `SfQIZcqvvms` (`strlcpy`, bound to `strncpy`). All three now follow their exported
contract, and `EmulatorLibcCxxLocale.StringNidsMatchTheirExportedNames` covers them through the symbol
table. The audit only covers names in that list, so mangled guest C++ exports stay unchecked.

Verified on `PPSA02929`: the menu shows `■New game■`, and a new game reaches the first area at 60 fps.

## Gameplay sweep on the current branch (2026-10-31)

Intel Arc A770, ANV Mesa 26.2.5, xe, 60 fps present limit, generic pad route or agent pad input. One
bounded run per title, native capture checked by eye, no hardware comparison.

| Title | Reached | fps |
| --- | --- | --- |
| `PPSA28311 - Absolum` | first area | 40.7 |
| `PPSA02929 - Dreaming Sarah` | first area | 60 |
| `PPSA13579 - Blasphemous 2` | gameplay | 59.9 |
| `PPSA15552 - Dead Cells` | gameplay | 59.9 |
| `PPSA09076 - DREDGE` | at sea | 26.4 |
| `PPSA09804 - GRIS` | first scene | 59.0 |
| `PPSA03355 - Hades` | gameplay | 59.7 |
| `PPSA03706 - My Friend Peppa Pig` | gameplay | 60.0 |
| `PPSA29802 - Plants vs. Zombies: Replanted` | gameplay | 59.6 |
| `PPSA20052 - Worms Armageddon` | gameplay | 60.0 |
| `PPSA17189 - Formula Retro Racing` | race | 57.0 |
| `PPSA03061 - Void Terrarium` | gameplay | 59.8 |
| `PPSA12544 - Hollow Knight: Silksong` | gameplay, black region still open | 59.9 |
| `PPSA06084 - Superliminal` | first area | 59.2 |
| `PPSA21402 - Balatro` | hand in play | 59.8 |
| `PPSA34971 - Hollow Knight: Voidheart Edition` | gameplay | 59.7 |
| `PPSA24643 - The Messenger` | gameplay | 60.0 |
| `PPSA06438 - Let's Build A Zoo` | first task | 59.8 |
| `PPSA04220 - JoJo's Bizarre Adventure: All-Star Battle R` | gameplay | 37.2 |
| `PPSA28997 - God of War Sons of Sparta` | gameplay | 59.9 |
| `PPSA21567 - Astro Bot` | title screen | 22.6 |

Not confirmed in this sweep:

- `PPSA22520 - ANIMAL WELL`: three outcomes on one build. One clean run, one with no presents until the
  timeout, one stopped 9 s in at `EXIT_IF(old_image_layout ...)`, `Utils.cpp:61` (`set_image_layout`), after
  "sampled texture type 13 bound as 2D". The image's tracked layout differs from the one the caller expects.
  Suggested direction: log the caller and both layouts at that check.
- `PPSA03969 - F.I.S.T.`: one run stopped at `shader emitter missing` (`ShaderSpirvGenerator.cpp`) on stage 2,
  `SLoadDwordx4` with format `Sdst4SbaseSoffset`, `s[32:35], s[28:29], 896`, crc `7b6e57dc`. The same title
  also shows the intermittent boot failures above.
- `PPSA09809 - OCTOPATH TRAVELER II` exit 139 at boot, guest read of NULL; `PPSA07393` exit 139 at about 4 s,
  guest write of NULL. Both are in the boot record above.
- `PPSA02070 - Don't Starve Together` stays at its EULA screen at 30.0 fps and needs input that was not sent.
  Minecraft stays at Select Character at 59.9 fps. Neither was driven further.
- `PPSA15552 - Dead Cells`: trails lasting seconds were reported by a player; not confirmed fixed.

## Link-time optimization on Linux packages (2026-10-31)

Host: Intel Arc A770, ANV 26.2.5, xe, kernel 7.2.11, GCC 16.2. Same source, same settings, 14 s window at the same
point of the route, one run at a time.

| Title | Scene | Without | With LTO |
| --- | --- | --- | --- |
| PPSA09076 - DREDGE | Dock, limited by the command processor | 26.5, 24.9 fps | 28.6, 26.7 fps |
| PPSA28311 - Absolum | First area, limited by GPU fences | 40.3 fps, 338 draws per frame | 37.3 fps, 370 draws per frame |
| PPSA21567 - Astro Bot | Bounded route | no error | no error, GPU totals equal |

Processor-bound scenes gain 7-8 % in both run orders. The Absolum runs reached a different draw count, so they show it
runs correctly and no speed claim. `scripts/package_linux.sh` now sets `CMAKE_INTERPROCEDURAL_OPTIMIZATION`: the emulator
and launcher build and link, and the launcher starts offscreen. Development builds stay without it: a link takes about a
minute. Windows packages stay without it because MinGW LTO was not tested.

## Suspended register waits poll every 100 us (2026-10-31)

Observed on `PPSA21567 - Astro Bot` gameplay route, Intel Arc A770: about 3.5
suspended `WAIT_REG_MEM` per frame whose producer is a guest store, so no host
signal exists and the wait polls. A 1 ms poll measured 1.1 ms, about 0.55 ms lost
per wait. Same binary, two runs per arm: 1000 us 16.7 and 17.3 fps, 100 us 18.7
and 19.9 fps. The gain is larger than the polling arithmetic predicts; the rest
was not explained. The route's scene mix varies between runs, so read this as
about +11 %, not an exact figure. A 100 us request measured about 170 us.

A 1 us timer slack (`PR_SET_TIMERSLACK`, Linux) cut that poll to about 120 us, but
frame rate did not measurably move. Five runs with it: 18.0, 18.4, 19.8, 20.2,
20.5 fps, mean 19.3; two without: 18.7, 19.9, mean 19.3. Commit b949f593b quoted
only the best two and overstates the gain. Same-code runs on this route spread by
2.5 fps, so a single A/B below about 10 % says nothing here.

## Released descriptor sets stay held up to 65536 (2026-10-31)

Past the old 8192 limit released sets returned to their pools. Allocation cost
went from 0.4 us to about 13 us per set once frees began, up to 50 ms per 5 s on
the same route. At 65536 frees were zero and allocation under 5 ms per 5 s. Frame
rate did not move (17.3 fps); the change removes bursts, not average cost. Peak
memory stayed within run-to-run noise (8.3-9.4 GiB), not separately isolated.

## Physical windows are whole 64 MiB chunks (2026-10-31)

- **Observed** (`PPSA21567 - Astro Bot` 01.018, Intel Arc A770, xe, Mesa 26.2.5, gameplay route):
  `vkQueueSubmit` took 172-274 us per call on the command-processor thread, 16-19 % of its wall time,
  against 11 us on `PPSA21402 - Balatro`. Temporary counters showed 2,360 live physical windows (1,871
  of them 2 MiB) against 16 imports on the lighter title, which gives about 0.1 us per imported object.
  The windows held 7,814 MiB inside only 142 aligned 64 MiB chunks. The per-object link to the kernel
  was not traced; it rests on this scaling and on the fall below.
- **Change:** a window is now the aligned 64 MiB chunk of the backing around the first page used,
  replacing the power-of-two sizes in "Shared physical device-address windows". 64 MiB is also the
  default `udmabuf` size limit. Discards still zero pinned pages in place, so a page that shares a
  chunk with a live range keeps its contract; unallocated pages in a used chunk are pinned and
  populated.
- **Measured** (same binary apart from the change; temporary counters in both):

  | Title | Windows | Pinned MiB | Submit us | Frames |
  | --- | --- | --- | --- | --- |
  | `PPSA21567 - Astro Bot` | 2,432 → 137 | 7,836 → 8,768 | 143-274 → 21-24 | 14.9, 14.7 → 17.3 fps at 295-297 draws/frame |
  | `PPSA28311 - Absolum` | 1,348 → 56 | 3,196 → 3,584 | 58-130 → 9-16 | different scene, no speed claim |
  | `PPSA09076 - DREDGE` | 711 → 38 | 2,152 → 2,432 | 39-58 → 11 | different scene, no speed claim |

  Peak process memory on DREDGE stayed at 2,717 → 2,702 MiB. Astro's was not measured at baseline;
  its pinned memory grows 12 %. `PPSA21402 - Balatro` holds 60 fps with 6 windows.
- **Open:** one Astro run per side after a repeat of the baseline; the first use of a chunk now
  imports 64 MiB at once and that single stall was not timed. Storage objects bound in place keep
  their own windows (35 of 36 lie inside a chunk window on Astro).
- **Later (2026-11-15, Astro dunes route, Mesa 26.3, temporary timers around the export and the import):**
  the first-use stall is the export (pin and `udmabuf` creation), not the device import. 64 MiB windows took
  12.4 ms median (145 imports, 8.5 ms median over all 262, p90 14.6 ms) against 0.28 ms median for the
  import; windows of 2-34 MiB, whose pages were already resident, took about 10 us per MiB. In gameplay a
  window was opened for as few as 15 resident pages and populated the other 16,369 in one call (31 ms);
  the long spans populated 7.9 of 9.0 GiB only by pinning. Exports of 31-68 ms near 77-80 s lie 3-5 times
  above the populate line; the timer included the physical-memory lock wait and the run's memory limit was
  not read, so those outliers are not attributed. In an earlier run of the route these imports were 37-65
  ms of command-thread time in five seconds at 26-30 fps, about 6 % of those seconds. Smaller windows would
  undo the submit cost above, so no change was made; moving the export off the command thread is the
  direction, not started.
- **Defect (2026-11-16):** the populated-page query (`SysLinuxVirtual.cpp`,
  `sys_virtual_query_shared_backing_data_pages`) issues one `lseek(SEEK_DATA)` per populated page, about 0.4 us
  each: 26-29 ms per fully populated 256 MiB span and 334 ms for 3.4 GiB on `PPSA03355 - Hades`. Exporting
  windows off the command thread or populating ahead makes more spans fully populated, so this query has to get
  cheaper first. Suggested direction: one bounded query per run of data pages instead of per page.
  **Fixed (2026-11-16):** the query counts a range's data pages with one `cachestat(2)` call (bounded to the
  range; a shmem page holds data while it is cached or swapped out, which cachestat reports as cached and
  evicted, the same pages `SEEK_DATA` treats as data). A range with no data or only data is settled by that
  count, a mixed one is split in halves, and a mixed range of 16 pages or fewer, or any range when the kernel
  lacks the call, is walked with `SEEK_DATA` as before. Measured outside Kyty on the same host with the two
  algorithms over a 256 MiB memfd: fully populated 23.2 ms -> 1.2-1.3 ms, half removed 11.7-12.2 ms -> 1.3 ms,
  16 of every 32 pages 10.4-11.6 ms both ways, every other page in one half 17.3 ms -> 12.9-13.1 ms; a quarter
  swapped out with `MADV_PAGEOUT` (cachestat reported 16,384 of 65,536 pages evicted) 22.4 ms -> 2.1 ms with
  every page still flagged; 2 GiB with 16 of every 32 pages 126 ms -> 122 ms, 2 GiB full 240 ms -> 13.7 ms;
  identical flags in every pattern. A page wrongly reported empty would be left out of the GPU import, so the
  swapped-out case matters. `CoreVirtualMemory.PopulatedSharedBackingPagesMatchMixedLargeInterval` covers the split
  (it fails when the fully populated branch is broken by hand). A page allocated with `fallocate` but never written is a hole to
  `SEEK_DATA` and cached to cachestat; product code only punches holes, but an experiment that preallocates
  the backing that way now imports those pages and is not comparable with earlier runs. In one `PPSA03355 - Hades` loading window the
  command thread's samples inside the query fell from 22 of 206 to 4 of 102 (against 24 and 21 inside the
  window export); that run's other timings are not comparable (another workload held two host cores, free
  memory was lower and the thread missed samples while in the kernel). No frame-rate claim.
- **Later (2026-11-16, `PPSA03355 - Hades` boot):** the same export, 8-16 ms per 64 MiB window, is the whole
  command-thread cost of the window-opening loading draws before the title's intermittent boot stop, which it
  does not cause; see "Early stops seen in
  the same sweep".

## Huge pages for direct memory: not adopted, GPU reads go through the IOMMU (2026-10-31)

- **Host fact** (Intel Arc A770, Ryzen 5 7600, kernel 7.2.11, default command line): the GPU's IOMMU
  group is in `DMA-FQ`, so every device read of system memory is translated. Identity mapping needs a
  reboot with another command line and was not tested, so its effect is unknown.
- **Microbenchmark** (stand-alone Vulkan compute, one invocation chasing a random 64-byte-stride cycle):

  | Set | Host pointer 4 KiB | Host pointer 2 MiB | dma-buf 4 KiB | dma-buf 2 MiB |
  | --- | --- | --- | --- | --- |
  | 16 MiB | 818-822 ns | 734-735 ns | 816 ns | 736-737 ns |
  | 64 MiB | 1,176-1,178 ns | 1,028-1,029 ns | 1,174 ns | 1,027-1,028 ns |
  | 512 MiB | 1,185-1,186 ns | 1,033-1,034 ns | not run | not run |

  The 2 MiB arms were confirmed with `AnonHugePages` and `ShmemPmdMapped`. `shmem_enabled=advise` on
  this host allows them without root; other hosts may not.
- **Trial** (`PPSA21567 - Astro Bot`, one run, temporary switch): `MADV_HUGEPAGE` on guest views plus
  populating each chunk through a 2 MiB-aligned view before its pin.
  - Only 1,110 MiB of 7,488 MiB became huge, because the guest touches most pages first through views
    with other alignments or on pages already split.
  - Some memory-heavy programs ran 5-10 % faster per call (`f4cfb9a5` 139.9 → 127.2 us, `ff2adfc8`
    3,057 → 2,739 us), others not at all (`c4a8f3bb` 70.8 → 70.1 us). The scenes were not identical.
  - The route was behind at the same wall time (117 against 129 windows, 43 s of GPU work against
    70 s), and the window held 12.2 fps. The cause of that delay was not traced.
- **Decision:** not adopted on one run with a slower load. Raising coverage means choosing page size
  before the guest's first touch, across view alignments. Open lead: at most 10-13 % per system-memory
  miss.

## Frame budget of `PPSA21567 - Astro Bot` against native rate (2026-10-31)

Host: Intel Arc A770, ANV 26.2.5, Ryzen 5 7600. 14 s offline window of the gameplay route: 19.9 fps, 272 draws per frame.

- **GPU:** about 36 ms per frame as the sum of timed segments (overlap between segments not excluded), so the GPU alone caps
  near 27 fps. 60 fps needs at most 16.6 ms.
- **Command processor:** 44.8 ms per frame including waits: draws 24.4 ms (89 us per draw), dispatches 8.2 ms, fence wait
  9.6 ms, register wait 8.2 ms. 35.6 submits and 113 render pass begins per frame.
- **Graphics thread samples:** 77 of 150 in our own command processing, 66 waiting, 7 in the driver. Moving only Vulkan
  recording to another thread would buy about 5 %.
- **Reading:** guest CPU code already runs natively, so the distance to native rate is GPU work per frame plus per-draw
  resolve on the graphics thread. Both have to fall; neither alone reaches 60 fps.
- **GPU top:** geometry `f4cfb9a5` 17 %, end-of-batch segment 15 % (its count follows submits; cause unverified), index
  `c4a8f3bb` 7.8 %, `55db270b` 7.2 %, compute `ff2adfc8` 5.8 %.

## Profile-guided optimization on Linux (2026-11-01)

Host: Intel Arc A770, ANV 26.2.5, Ryzen 5 7600, GCC 16.2. Same source, LTO in both arms, one 240 s training run of
PPSA21567 - Astro Bot, then the same title in an 18 s window at the same route state (252 draws per frame in both arms):

| Measure | LTO | LTO + profile |
| --- | --- | --- |
| Draw processing | 71.1 us | 63.2 us |
| Dispatch processing | 57.8 us | 49.0 us |
| Frame rate | 23.5 fps | 24.6 fps |

Per-draw work falls 11-15 %. The frame rate gain is inside the same-code spread (about 2.5 fps): the freed time moves
into GPU waits here. A second pair ended at different scenes (draws 67.9 and 62 us), so it gives no frame rate claim.
Other titles were not measured.

**Adopted as a build option (2026-11-03).** `KYTY_PGO=GENERATE` builds an instrumented emulator that writes its
counters to `KYTY_PGO_DIR` when it exits or receives `SIGTERM`; `KYTY_PGO=USE` rebuilds the same build directory from
them with `-fprofile-correction -fprofile-partial-training`, so code the training did not reach stays optimized for
speed. CI cannot train on titles, so release builds stay without it; `scripts/package_linux.sh` passes `KYTY_PGO` and
`KYTY_PGO_DIR` through. Steps in `README.md`, "Profile-guided builds".

Trained on two `PPSA21567 - Astro Bot` runs to the dunes and one `PPSA09076 - DREDGE` run to the dock, GCC 16.2, LTO in
both arms, same source:

| Workload | Without | With profile |
| --- | --- | --- |
| `PPSA09076 - DREDGE` dock, first pair | 26.4 us per draw, 30.3 fps at 1,043 draws per frame | 21.4 us, 38.1 fps at 994 |
| `PPSA09076 - DREDGE` dock, second pair | 22.0 us per draw, 32.4 fps at 1,171 draws per frame | 20.1 us, 32.8 fps at 1,230 |
| `PPSA21567 - Astro Bot` dunes, recorded route, 140-205 s | 103.1 us per draw, 13.1 fps | 95.9 us, 14.0 fps |

Per-draw work falls 7-19 %. The DREDGE scenes differ in draw count between runs, so their frame rates do not compare
directly; the Astro pair is one run per arm, inside the same-code spread for frame rate.

**Defect found on the way: the replaced allocation functions were inlined.** The first profile-guided build stopped at
boot of `PPSA21567` on `header == nullptr || header->magic != mem_block_magic` (`MemoryAlloc.cpp`), freeing the copy of
an AMPR command-buffer state. With the profile, GCC inlined `operator new` and `mem_alloc` into the caller; it assumes a
replaceable `operator delete` does not read the object, so the block header stores looked dead and were removed, and
`operator delete` found no header. The replacements are now `noinline`. Any link-time optimized build could hit the
same removal when the inliner's choices change.

## Static TLS offsets follow the module alignment (2026-11-01)

`PPSA07393 - Gori: Cuddly Carnage` faulted at boot: guest code at `0x9018ef83d` reads a pointer at `fs:-0x2d0` and
increments through it. The module declares a TLS size of `0x2d1` with alignment 8, so the linker placed its block at
offset `0x2d8`; the loader rounded to 16 and used `0x2e0`. The read landed in zeroed TLS instead of the relocated cell.

The offset now rounds to the module's own `p_align`, and the thread pointer alone stays 16-aligned. The old layout was
wrong in seven titles: `PPSA13579 - Blasphemous 2`, `PPSA09076 - DREDGE`, `PPSA03969 - F.I.S.T.: Forged In Shadow Torch`,
`PPSA09804 - GRIS`, `PPSA34971 - Hollow Knight: Voidheart Edition`, `PPSA07393` and `PPSA28997 - God of War Sons of Sparta`.
A rewrite that cleared thread TLS pointers by their shape was removed with it; it had been added when TLS BSS was copied
wrongly and hid the same class of error.

**Verified:** 75 s strict runs at 60.15 fps in Blasphemous 2, GRIS and Hollow Knight, 60.2 in God of War and 48.15 in
DREDGE. Unit test `StaticOffsetFollowsModuleAlignment`.

**Open in `PPSA07393`:** the boot passes and the run now exits at `DepthStencilBuffer - Crosses - StorageTexture`: a
storage view of exactly the stencil plane of a 3456x1944 D32S8 target (tile 24), type 13 array, one layer, in a compute
pass. An arrayed stencil view only moved the refusal to `storage image has no compatible Vulkan view` (the plane has no
storage format), so it was reverted. A fix needs an R8 storage plane with store-back, as depth storage planes have.
Later: the run passes this stop and reaches its settings screen; the seed and store-back of that stencil plane remain
unverified. See "Large wave32 compute in `PPSA07393 - Gori: Cuddly Carnage`".

Storage views also gained two overlaps found by the same sweep: a view crossing a CPU-uploaded texture
(`PPSA34971`, back from exit 65 to 60.15 fps) and a storage texture inside a writable CPU-uploaded storage buffer with no
device write (`PPSA07393`). The second is only verified to pass the stop; coherence of its seed against an in-flight
write was not checked.

## Pipeline cache: working set, lookup and persistence (2026-11-01)

`PPSA03969 - F.I.S.T.: Forged In Shadow Torch` looked frozen for 20-35 s at a time after its first load. Agent and
`perf` samples put the command processor in `vkCreateGraphicsPipelines`. Three separate defects, none vendor specific:

1. **Eviction by age.** The in-memory cache held 512 pipelines and evicted in slot order, so the entries a title draws
   with every frame went first. The title uses over 1,000. It now evicts the least recently used entry and holds 4,096.
   Driver blobs keep the compiled code either way, so the cap costs little more than the entry objects.
2. **Linear lookups.** Every draw scanned the entries, and releasing a lease scanned them per pipeline. Lookup now goes
   through a hash of the shader identities, and a pipeline remembers its slot.
3. **Blobs never saved.** Each title's blob was capped at 128 MiB, equal to the session write budget, and every checkpoint
   rewrites the whole blob. This title's blob reached 122.9 MB: one write used the budget, so pipelines compiled later were
   compiled again on every launch. `PPSA21567 - Astro Bot` (63.6 MB) got two writes per session. The cap is now 512 MiB and
   the budget four caps. The checkpoint interval grows with the bytes the session wrote (30 s per 64 MiB), so a title that
   keeps adding pipelines writes less often, and a session with no new pipeline writes nothing.

Same route, 120 s, Intel Arc A770, ANV Mesa 26.2.5:

| | Before (clean build) | After (diagnostic build, slower) |
| --- | --- | --- |
| Evictions | 799 | 0 |
| Graphics pipeline misses | 1,197 | 960 |
| Time in misses | 58.1 s | 44.7 s |
| Presents at 120 s | 1,300, stalled since before 90 s | 1,469, no miss since 90 s |

With saving fixed the blob grew from 122.9 MB to 212.7 MB over four clean runs, and presents at 40 s reached 1,091 where
the clean build had 1,103 only at 60 s. Driver feedback from one run: 837 of 907 creations hit the driver cache in under
20 ms, 26 misses took over 200 ms and account for most of the time (up to 5 s for one pipeline). A counter of shader pairs
compiled again was misleading (415 with no eviction at all): two entries with equal hashes can differ in `ids`. Do not
reuse it.

Going faster exposed a further stop, fixed: a 2688x1512 storage view over a 336x189x32 volume at the same address, a
recycled arena the multi-parent path already accepted; the single-parent path now compares layouts the same way.

**Correction (2026-11-15).** "A session with no new pipeline writes nothing" did not hold. Every pipeline creation
marked the cache dirty, including hits, and the driver serializes an unchanged cache in a different byte order. The
digest check therefore saw a new blob, and `PPSA21567 - Astro Bot` rewrote its 136 MB blob about 25 s into every launch.
On a btrfs volume with asynchronous discard, that write burst stalled the disk long enough to block SPIR-V store reads
on the ring thread for 1-2 s each. Pipeline creation now chains creation feedback, and only a pipeline the driver did
not find in the application cache marks the cache dirty. Evidence is in the robot platformer record "Freezes from the
pipeline cache and array uploads (2026-11-15)".

## Guest small-block free lists corrupted by partial-line device writes (2026-11-01, fixed 2026-11-02)

Host: Ryzen 5 7600, Arc A770, ANV Mesa 26.2.5, clean LTO build, 60 fps limit. Fixed by `0c26c49a8`.

`PPSA09809 - OCTOPATH TRAVELER II` faulted popping the 16-byte bin of the per-thread free list, reached through
`pthread_getspecific` (read through `0x100000000` at `0x901449749`). `PPSA03969` faulted the same way once, reading
through `-1` at `0x900dc6c0e`. The list head came from the first eight bytes of a block on the list, so a freed block held
stale bytes. Baseline on `PPSA09809`: about 1 crash in 5 boots.

Cause: the guest binds writable storage V#s on 4-byte counters inside small heap blocks whose 16-byte neighbours hold
free-list links. `GuestDeviceAddressBindInPlace` bound them over imported guest pages, so device writes hit guest memory.
A standalone Vulkan test (memfd, udmabuf, imported memory; one CPU thread stores in a line while the GPU writes 4 bytes of
it) shows the mechanism without any title:

| Device access on the 4 bytes | Arc A770 | Raphael iGPU (RADV) |
| --- | --- | --- |
| Store, atomic, fill or copy, CPU bytes in the same 64-byte line | reverted to an older value about once per submit (45,782 in 45,891 submits) | 0 |
| Same, CPU bytes at +64 | 0 | 0 |
| Shader read only | 0 | 0 |
| Fill of the full line | 0 | 0 |

All 6 importable memory types behave the same on Arc, so import memory type is not a cure. NVIDIA not tested.

Runtime evidence on `PPSA09809`, 25 s boots: in-place binding off 0 crashes in 15; rejecting partial-line binds 0 in 15;
the shipped rule, clean binary, 0 in 15, and 45-60 fps over a 60 s run.

Fix: a device write into guest memory is allowed only for whole lines or ranges of at least 64 KiB, checked at bind,
publication and fill. Smaller partial-line ranges take the host write-back, which copies exact bytes. The size limit exists
because `PPSA21567 - Astro Bot` keeps its heavy storage in 10-32 MB objects with 16-byte starts: refusing those cost
24-27.5 fps against 29.5-31.5 in the hub. With the limit, the scene then called the hub measures 28.5-32.9 fps warm against the earlier 31-39. That window was a cinematic and a pause menu, not play (`docs/titles/robot-platformer.md`, 2026-11-02). In the dunes, single runs give 12.3-13 fps with the limit and 13.6-14 without, a loss of about 7-10 %, spent on a few small objects with pending publications (a counter
right after a 16 MB buffer, for one). The first run after a rebuild measures 15-26 fps: pipeline creation, not this rule.

Strict matrix, 33 folders: 27 interactive, 1 presenting, 5 invalid, 0 crashes, against 25, 0, 5 and 2 host crashes before.
`PPSA03969 - F.I.S.T.: Forged In Shadow Torch` went from a host crash to interactive; its boot crash was not traced separately, so sharing this
cause is inferred from the change. On an earlier revision of the rule one `Blasphemous 2` boot exited 0 at launch; it did not
repeat in 2 reruns or in this matrix, unexplained. `PPSA09809` presented 15 in this matrix against 276 in the earlier one:
the window ends at stability, and the 60 s run above shows the rate.

Excluded on the way: guest double free at the API level, physical aliasing, recorded emulator writes, page tracking, stale
pointer writes of 16 bytes or less, wrong import binding (the GOT holds the right mutex and self functions), allocator lock
violations (none in a crashing run), a CPU self-copy of in-place ranges, out-of-bounds shader access (robustBufferAccess on).

Open: the two edge lines of objects of 64 KiB or more remain exposed on Arc. Rejected ranges were guest memory type 12 in
`PPSA09809` and type 11 in `PPSA21567`; a rule keyed on the type could recover the Astro cost, but the meaning of the types
has no evidence yet and the rule would leave CPU-hot data in type 11 unprotected, so it was not adopted. The cause inside the
Arc memory path was not identified; the test shows the behavior only.

`pthread_getspecific` is not a performance lever: in a 20 s profile of the `PPSA21567 - Astro Bot` hub it and the mutex under it
take about 1.5 % of process samples, spread over guest workers, and the command processor thread holds 50 of the 330 mutex samples.

The preset weak-pointer fault recorded in `docs/titles/mechanical-fist-platformer.md` also got more frequent as the cache
warmed: 2 faults in 4 warm clean runs, at under 30 s, and none in the one run with `perf` attached. Not retested as its own
case after this fix.

## Storage scans and image fills in `PPSA28311 - Absolum` (2026-11-01)

Host: Ryzen 5 7600, Arc A770, ANV Mesa 26.2.5, clean LTO build, 60 fps limit. AMD and NVIDIA not tested.

Averages hid the limiter: frame time was bimodal (p50 17 ms, p95 112 ms, 416 of 1206 frames above 50 ms). A fence stack
trace attributed the waits:

| Site | Wait in 62 s | Calls |
| --- | --- | --- |
| Command buffer release in flip | 6.13 s | 721 |
| Region fill, new sampled image | 3.16 s | 8594 |
| Region fill, new storage image | 2.54 s | 8128 |
| Submit backpressure | 2.61 s | 735 |
| Quiesce per guest map or unmap | 2.22 s | 7607 |

Changes:

- **Incremental storage scans.** Each draw walked about 250 writable storage objects, about 90 times per frame, because one
  compute shader binds a small writable buffer at a new address about 2900 times per second. A memo per consumer queue now
  scans only the objects that changed since its last clean scan. Anything that is not an in-place object, a heap removal and a
  device-address registration invalidates the memos. Command processor CPU 44.2 -> 31.6 % of a core, no fps change alone. A
  single global memo was measured first and is useless here, since every walk has about 0.5 inserts.
- **Image fills without a CPU wait.** Region fills copied into staging and waited on a fence, about 0.33 ms each and 270 per
  second. They now record into one batch on the util queue. Every later submission flushes the batch first and waits for it
  with the util queue timeline on the device, so ordering against consumers holds on any queue. The batch is bounded to
  64 MiB open and 4 in flight. Destroying an image waits only if a batch still writes it. Nothing here depends on the vendor.
  Fills through other paths still wait as before.

Result: the first gameplay window went 33.9 -> 39.9 fps in the sweep, and held 41 fps with no frame above 50 ms in the 10 s
windows from 60 s to 90 s of a 100 s run. The same sweep on `PPSA21567`, `PPSA21402`, `PPSA09076`, `PPSA09804`, `PPSA03355`
and `PPSA17221` shows no change and no crash. `PPSA02070` reached a different menu screen, so its 30 vs 40 fps does not
compare.

Open in this title: `GpuMemory::RebuildHeapIndex` and its sort are 57 % of the guest thread (38 % of a core), rebuilt on every
heap add and remove. Staging is still allocated per fill.

## Render target aliased by a storage view of another format (2026-11-01)

`PPSA03969 - F.I.S.T.: Forged In Shadow Torch` stopped at `RenderTexture - Equals - StorageTexture`: a device-written
`B8G8R8A8` render target and a `10_11_11` storage view over the same 64 KiB blocks, 2688x1512, tile 27, EXIT 65. The alias
plan accepted only equal formats and the 8-bit four-channel family. Memory holds one set of bytes, so the view sees them
whatever its format, and Vulkan copies between any two formats of one texel size unchanged. The plan now accepts any such
pair; different texel sizes stay refused. The title then ran the full 120 s run without a stop. Pixels of this view were
not compared against a reference.

## Large wave32 compute in `PPSA07393 - Gori: Cuddly Carnage` (2026-11-02)

The title stood at 3.9 fps on its brightness settings screen on an Intel Arc A770 (ANV, Mesa 26.2.5), clean LTO binary,
fixed input route, frame limit 60. Shader `eb48c258` is one flat block of about 143,000 SPIR-V operations using 16-bit
packed arithmetic and 404 `ds_swizzle` and `ds_bpermute` instructions, and took 128 ms per dispatch. The guest aborted
when a cold compile stalled it near 120 s.

| Change | Result on the screen above |
| --- | --- |
| Wave-sensitive wave32 above 64 VGPRs runs as two 16-lane parts where the host allows exact width 16 | 5.8 fps; no cold stall abort |
| 64 KiB `R_X` storage detile by whole blocks, zero blocks skipped | 8.2 fps |
| Per-lane exchange fixed, one rendezvous instead of two | 11.0 fps; frame byte-identical to the previous capture |
| Float min and max through `NMin`/`NMax` and one equality test | 12.7 fps, offline 100,933 -> 61,013 instructions and 3.26 M -> 1.69 M estimated cycles at SIMD16 |

`eb48c258` now takes 39 ms per dispatch; the frame is 77 ms with 57 ms of fence wait, so the title stays GPU-limited.
AMD and NVIDIA hosts keep native wave32 (minimum or fixed width 32) and were not tested; the min and max lowering is the
only one of these changes that reaches them.

**Defect fixed.** `%split_read` lowers through `OpGroupNonUniformBroadcast` with one elected publisher per part, which is
only correct when every lane asks for the same lane. `ds_swizzle` and `ds_bpermute` compute a target per lane and went
through it, so all lanes received one value on every split wave. They now use `%split_lane_read`. That helper stores
every lane in the exchange area and keeps two banks selected by exchange parity: the bank of one exchange cannot be
reused before every part has finished reading it, so the second rendezvous is gone. The exchange area therefore grows
by 128 dwords per guest wave on every split shader, and the rendezvous `SplitWaveDsOrder` adds is skipped for these two
instructions, which touch no LDS. The menu frame did not change, so this screen does not show the correction by
itself; a scene whose output depends on those values was not identified.

**Min and max.** The old lowering compared each operand against zero and tested both for NaN. `NMin`/`NMax` give the
result for one NaN operand. A NaN first operand still selects the second, which keeps two NaNs returning the second
operand. An equality test routes equal operands to a bitwise OR (min) or AND (max), which is the identity for equal
non-zero values and orders signed zeros. The arithmetic interpreter suite runs the emitted contract, including
signaling NaN. On a host that flushes denormals, a denormal compared equal to zero can pass through min unflushed.

**Excluded by measurement on `eb48c258`:**

- Rendezvous cost: replacing `%split_lane_read` with a subgroup shuffle (wrong results on purpose, private cache) gave
  48.6 ms per dispatch against 39 ms, so the exchange is not what limits it.
- EXEC guards: rewriting all 3,902 guarded selects offline leaves the instruction count at 61,001 of 61,013; the
  compiler already folds them because this shader keeps a constant EXEC.
- Forwarding written 16-bit halves to later extracts within a block: offline 1,083 of 5,905 extracts, 61,013 -> 59,246
  instructions, 3 %.

**Validation.** Strict matrix, warm cache, against the previous baseline of the same day: 27 interactive and 1 controlled
timeout (unchanged) against 25, 2 and 1 host crash. `PPSA09809 - OCTOPATH TRAVELER II` crashes
intermittently before these changes, so its clean pass here is not a fix. `PPSA21567 - Astro Bot` warm: main menu 22-25
fps and 31 fps entering the hub at the end of the bounded run, no visual change at the capture. Hub fps past that point
was not re-measured in this run.

**Open:** the frame still creates about 8 objects per flip in one arena (shaders `41a73222` and `ff442d33` write
transient storage textures; zero-seeded guest bytes change their hash each frame). The route stops at this settings
screen, so gameplay of this title has not been measured.

## Attribute words in shader identity for `PPSA03969 - F.I.S.T.: Forged In Shadow Torch` (2026-11-02)

Observed: the title compiled for minutes on every boot and its SPIR-V store kept
growing (105.8, 127.6, 175.7 MB over three runs). 140 s run with timed creates: 157
driver compiles for 81.5 s; 1038 creates held 299 guest VS as 626 variants, 308 guest
PS as 539 variants, 340 guest pairs as 889 variant pairs. Driver hits cost about 0 ms,
so extended dynamic state is not the lever for this title.

Cause: two equal-size store entries of one program differed only in `OpConstant`
values with no reference in the module, the attribute-table words. Bits 27-31 of those
words change (`0x2540`, `0xc0002540`, `0xf8002540`) with the low 27 bits fixed. They fed
both the shader id and the module bytes, so the driver saw a new program. Whether the
bits are stale guest memory is not established.

Changed:

- When a program uses guest device addresses, a table `S_LOAD` reads guest memory at
  run time and the snapshot never reaches the module, so the snapshot is cleared. A
  load mapped by a dynamic record or an extended base keeps it.
- Unwritten pixel targets clear their stale order and number; no emitter reads them
  after the mode check.
- `OutOfBounds` left the vertex id: only logs and traces read it.

Verified (Intel Arc A770, ANV 26.2.5): same 340 guest pairs now give 333 VS, 377 PS and
444 variant pairs. Two priming runs, then a clean warm run reaches gameplay at t=50 s
instead of 110-130 s, with no 0 fps window and 11.7 fps. Capture correct. Unit suites
pass. One boot crash in the five runs (exit 139 before the agent endpoint, no dump),
consistent with the open NULL guest pointer crash but not proven to be it.

Programs without guest device addresses load the words as live constants. A scan of the
guest code now keeps only the bits it can observe: a straight line of `S_BFE_U32`,
`S_AND_B32` with a constant, `S_LSHL_B32` whose SCC is dead and `S_MOV_B32`; any other
reader, a branch or a live SCC keeps the whole word. Result, warm run with timed creates:
16 driver compiles for 3.0 s, against 142 for 37 s before, 317 VS and 427 variant pairs.
Clean warm: 11.7 fps, gameplay at t=50-60 s. Full tests: 108 of 108 CTest entries passed.
Strict matrix: 27 interactive, 1 controlled timeout, 5 invalid fixtures, as before.

Image check: masked and unmasked runs both render correct characters and geometry, but
the cinematic advances by wall clock, so equal frame numbers show different shots and no
pixel comparison was possible. One masked capture in a fast shot shows blur with white
streaks; the same shot was not captured unmasked.

Open: 14 variants remain on bit 27 where a shifted word reaches an `S_LOAD` offset, kept
because that reader demands the whole shifted value. The priming cost is one cold pass
for every title that used these ids. AMD and NVIDIA not run.

## Render engine hang evidence for `PPSA03969 - F.I.S.T.: Forged In Shadow Torch` (2026-11-01)

About 1 run in 6 reset the render engine (`Timedout job`, `vkWaitForFences` -4 after about 680 ms). Two kernel
devcoredumps stopped at the identical draw sequence by kernel hash, and the only loops in those kernels are the GDA
binary search. Its midpoint `(lo + hi) >> 1` wraps for `hi >= 2^31` and loops forever on any vendor, so the search now
halves the gap and is bounded to 32 steps. After the change no reset in 5 warm runs that reached gameplay. With the old
rate that has a 33 % chance by luck, so the cure is not proven; a recurrence at the same draws would exclude the loop.
The table lifetime was audited without finding why `hi` could be garbage: only CP-level end and execute submit, readers
per queue clear on exact acknowledgment, and quiesced release drains the rings.

Recurrence (2026-11-02, translator 202, boot under gdb, 1 of 17 tries): a render engine reset at the same two draws
(94308 and 42012 vertices, same vertex program and fragment program sizes), waiting at the CS stall after them. Every
loop left in those kernels is the bounded search: `lo < hi`, the midpoint lies in `[lo, hi)`, and each step shrinks the
gap whatever the table holds. So a shader loop no longer explains the hang and the midpoint change is not its cure. The
hung job starts with several driver rectangle operations before the first of those draws, in both dumps. Lead not tested:
`INTEL_DEBUG=reemit` cured a driver stale-state hang on this host before; at this rate it needs many runs per arm.

**Recipe:** the driver exposes the last dump in sysfs under `devcoredump/data`; writing to it dismisses the dump so the
next hang is captured. Batch buffers and kernels decode with `iga64`; compare kernel hashes between two hangs.

**Excluded by measurement:** `-march=x86-64-v3` (11.6 against 11.7 fps), a shared empty `Vector` (29.7 against 28.9
us/draw), skipping the wait of a DMA copy (the fence only moves), a free-list index in the transient pool (31 against 29
us/draw). `spirv-opt` performance passes do not shrink `eb48c258`'s compile enough to matter.


## Descriptors loaded from guest tables and the AMD matrix (2026-11-02)

- **Observed.** `kyty_agent games-matrix` on RADV (AMD Raphael iGPU, 2 CUs, Mesa 26.2.5, clean build on translator 202): 28 attempted, 25
  interactive, one controlled timeout, one presenting at exit, and `PPSA01341 - Demon's Souls` stopped by a GPU VM fault (`SQC (data)`,
  permission fault, then a gfx ring timeout). The fps of this GPU say nothing; the run checks correctness only. NVIDIA has no host here.
- **Cause found.** Nested-table and GS user-data loads keep reading guest memory, and their records only name the bound resource. Their
  image and buffer consumers still use the descriptor's first register as the descriptor slot, so they indexed the array with the raw guest
  base. `RADV_DEBUG=hang` reports showed the faulting address equal to the descriptor set plus that base shifted by the descriptor size. Mesa's
  Intel driver clamps an out-of-range index, which hides the defect when one resource is bound and picks the wrong one otherwise.
- **Change.** The guest load stores its binding's words into the mapped dwords, as a mapped load does. Translator 203, geometry 98.
- **Verified.** Unit and integration suite 108 of 108. Intel matrix: 26 interactive, 5 invalid fixtures, Demon's Souls presenting, and F.I.S.T.
  `PPSA03969` one known boot crash (exit 139 at 27 presents, the recorded guest race). `PPSA21567 - Astro Bot` reaches the hub at 37 fps.
- **Open.** Demon's Souls still faults on RADV after this change (same address in two of three runs, another in one). The shader of the last
  report samples through a raw register slot of a load the fix should have covered; that report predates the generalised fix, and the fault after
  it has no report yet. The fix is therefore recorded as correct by contract and not as the cure of this title.

## Context request retries in phase with guest sleeps (2026-11-02)

- **Observed.** `EmulatorKernelProcess.ContextRequestsReachSleepingThreads` failed intermittently in CI with both DevTools
  configurations: request counts stopped at single digits of 200 and the 5 s waits expired. Not reproduced as a failure on the
  Ryzen 5 7600 host, but the same starvation was measured there.
- **Cause.** A signal that misses a safe point re-armed a fixed 100 us retry, the sleep length of the test's targets. The retry
  then kept landing as the sleep returned (`RCX == RIP`, `RAX == 0`, which proves no interrupted syscall), never inside it. On two
  host cores: 4 903 to 35 149 deferred signals and 444 to 3 728 ms per test. On all cores a 100 us period took 390 to 1 315 ms,
  while 105 us took 52 ms with 84 deferrals.
  Every deferral in those runs had that register state, which excludes a lost signal as the cause of the stall.
- **Change.** Each retry of a thread uses a different delay, 100 to 163 us, so no periodic sleep stays in phase with it. The safe
  point proof is unchanged.
- **Verified.** On two cores, 18 to 26 deferrals and 49 to 51 ms over six runs; guest sleeps from 50 to 500 us stayed at 48 to
  54 ms. Unit and integration suite 108 of 108 with one skipped. No title was run for this change.

## `NpGetState` writes through a null state pointer (2026-11-02, open)

- **Observed.** `NpGetState` in `source/emulator/src/Network.cpp` (line 4786) logs a warning when `state` is null and then
  stores the signed-out value through it at line 4790. A guest that passes a null pointer crashes the host instead of getting
  an error. Found while reviewing the sign-in setting; no title has been seen to pass null.
- **Direction.** Return the NP invalid-argument error for a null `state` once its code comes from a trace or a published
  contract; the file has no NP error constant to reuse yet.

## Float min/max on the host, unmap drains and write-fault shape (2026-11-10)

Host: Arc A770 (ANV, Mesa 26.2.6, xe) and the Ryzen 5 7600 Raphael iGPU (RADV, same Mesa); revision `bf43d7646`; strict
runs with `KYTY_PRESENT_FPS_LIMIT=60`; the counters were temporary and are not in the tree.

- **Plain `NMin`/`NMax` cannot replace the exact f32 min/max lowering in compute modules on either host (excluded for
  the compute stage; pixel and vertex stages, where most uses are, were not probed).** A standalone compute module
  evaluated the translator's exact pair (`FloatMinMaxPair`, non-IEEE text), plain GLSL `NMin`/`NMax`, and
  `OpIsNan(a) ? b : NMin(a, b)`, each alone and in the MIN3, MAX3, MED3 and clamp-to-[0, 1] compositions, over all 29,791
  triples of 31 edge values (signed zeros, infinities, extremes, denormals, quiet and signaling NaNs with payloads) plus
  65,536 random triples. Ordinary operands, one NaN, mixed-sign zeros and both clamp orders matched the exact form bit for
  bit everywhere. With two or more NaN operands the plain form differs: ANV only when a signaling NaN is involved (it
  returns the second operand's payload with the quiet bit set, `0x7f800001` -> `0x7fc00001`), RADV also with quiet NaNs
  (it returns the first operand's payload). Denormal operands differ on both because both drivers flush them. The cost
  the plain form would save is bounded: 5,174 cached modules carry 4-5 % extra operations in pixel and compute stages
  for the exact form, and ANV's estimate for the four heaviest compute modules gave 14-30 % fewer instructions, but one
  of them got 22 % more estimated cycles with twice the spills.
- **Open lead: `OpIsNan(a) ? b : NMin(a, b)` matches the exact form on every non-denormal class on both drivers** (three
  operations instead of nine). It relies on the drivers ordering mixed-sign zeros like the guest, which the SPIR-V
  definition leaves open, and its denormal results differ only where the exact form itself is wrong (next item). Not
  built: it needs a device probe, a shader-cache key bit and a measured cycle gain first.
- **Defect, open: the signed-zero tie merges flushed denormals into a value neither operand has.** `FloatMinMaxPair`
  (`source/emulator/src/Graphics/ShaderSpirvVector.cpp`, lines 75-78) takes the bitwise OR (minimum) or AND (maximum) of
  the operands whenever `OpFOrdEqual` holds. Both drivers flush f32 denormals in the compare, so `min(+0, 0x00000001)`
  returns `0x00000001` (the guest returns `+0` under either denormal mode), and on ANV `min(0x00000001, 0x00000002)`
  returns `0x00000003`. Direction: merge only when both operands are zeros, `((a | b) & 0x7fffffff) == 0`, and let the
  host result stand otherwise. No title has been seen to depend on it; denormal operands of min/max are rare.
  A change in that direction was built on 2026-11-10 and not committed. The arithmetic contract test, with its
  interpreter made to flush f32 denormals in float compares as both measured drivers do, failed before it
  (`min(+0, 0x00000001)` returned `0x00000001`) and passed after; CTest 108 tests, 107 passed and 1 skipped. One
  `PPSA21567 - Astro Bot` run with it showed a banded cinematic frame that no clean run has captured (robot platformer record of
  2026-11-10), so it waits for that control. The device result for denormal operands was not re-measured, and the
  f16 pair (`ShaderSpirvF16.h`, lines 491 and 506) has the same merge and was not checked. A translator change
  also needs a private `KYTY_VULKAN_PIPELINE_CACHE` file: a new version deletes the title's shared pipeline blob
  of other versions (`RemoveReplacedBlobs`, `PipelineCacheStore.cpp`).
- **Unmap and protect drains: no events in two titles (not an exclusion).** Every GPU-accessible unmap, protect or
  invalidate drains all rings and command processors (`Gpu::RunQuiesced`). Counters on the three lifecycle callbacks and
  on the drain itself read zero for 110 s of `PPSA21567 - Astro Bot` (boot, load, gameplay) and of `PPSA03355 - Hades`
  (boot to first gameplay). Engagement is shown by code reading only, so narrowing the drain stays unmeasured, not
  disproven.
- **Write faults: closed for Astro, a load-time lead for Hades.** Astro faults 233-309 times/s with 2.5-3.1 ms/s spent in
  the handler: no fault scheme can return more than that. Hades faults 0.97-1.27 M times in 110 s, peaking at 34,000/s
  and 115 ms/s of handler time during loading and ~7,000/s in gameplay, with RSS flat at 4.2-4.4 GiB, so the faults are
  rewrites of existing memory per GPU epoch. 96 % land within 16 pages of one of the last eight faults, 98 % in the same
  2 MiB, 24 % on an adjacent page. Opening a 64 KiB run per fault would cut most of them, but consumers ask whether a
  whole registered range changed (`GpuDirtyPageTracker::ChangedSince`), so marking a page the guest did not write makes
  every object over it re-read guest bytes. That is safe only when every record over the extra page also covers the
  faulting page; the handler has no per-page record set, so the change is deferred. Outcome metric if resumed: Hades
  frames at a fixed time, or time to gameplay.

## Depth-copy pipelines destroyed at eviction while recorded (2026-11-11, open)

- **Observed.** The depth-stencil copy renderer keeps at most 512 specialized pipelines. Above that,
  `source/emulator/src/Graphics/DepthStencilCopy.cpp` (line 678) evicts one round-robin and destroys
  it at once (`vkDestroyPipeline`, line 761), with no lease to the recording that bound it and no
  deferral until its submissions complete. Found while checking the graphics pipeline bind sites;
  no title has been seen to exceed 512 depth-copy pipelines.
- **Trigger.** More than 512 distinct depth-copy pipelines while a recording or a pending submission
  still references the evicted one: the destroy is then invalid Vulkan usage.
- **Direction.** Lease the pipeline to the recording, as the draw pipeline cache does, or defer the
  destroy until the submissions that used it have completed.

## Staging of large image fills (2026-11-15)

- **Observed.** Every image fill above the 4 MiB pooled size created, mapped and freed its own host-visible staging
  buffer. On `PPSA21567 - ASTRO BOT` a 22,413,312-byte texture spent 4.3-6.0 ms in the upload and 1.2-2.5 ms in
  Vulkan allocation of its 9.4-13.8 ms median create, on the command-processor thread, and streaming seconds created
  dozens of them.
- **Changed.** Completed fills hand dedicated staging buffers to a free list bounded at 128 MiB, and a fill takes the
  smallest one that holds it and is at most twice its size (db6d7c132). Pooled staging still goes back to its pool:
  keeping it too, `PPSA17221 - Minecraft` then cost 8.80 us per draw in its dense view against
  5.82 before.
- **Verified.** Astro dunes route, two runs: median create 6.9 and 7.9 ms, upload 1.5-1.6 ms. Minecraft world, one
  run: 5.33 us per draw in the dense view. Unit tests 2668 of 2679 (11 skipped), the three repository gates, and
  `PPSA06084 - Superliminal` playable-regression at 12 of 15 with the same failing gates as before. Arc A770 on Linux
  only; other drivers were not run.
- **Limit.** The free list is released only when the test fixture unbinds a context, like the in-flight fills;
  replacing the graphics context during a title would need the same release.

## NGG front proofs repeated for rebuilt vertex programs (2026-11-15)

- **Observed.** The width-neutrality proof of a fused NGG front walks every vertex and primitive count of the wave
  (4,097 analyzer passes at wave 64) and took up to 21 ms per program on the command-processor thread. It was held
  per vertex program, and a program rebuilt from the same bytes proved it again. On the
  `PPSA21567 - ASTRO BOT` dunes route one run made 309 proofs of 59 distinct programs: 2,357 ms of the 2,421 ms
  were paired with a fingerprint, 1,909 ms of them on code already proved. The same address and checksum were
  inserted up to six times in a run with no cache clear and no uncached program; the cause was not established.
- **Changed.** Programs take their verdict from a registry keyed by the content fingerprint and the parse boundary,
  bounded at 4,096 entries and not flushed by invalidation (fc40c5e86).
- **Verified.** Same route: 59 proofs and 427 ms (against 238 and 1,890 ms, and 309 and 2,421 ms, in two runs
  before). A cross-check run recomputed the proof on the first draw of every program and compared it with the
  shared verdict: at least 175 checks, 117 of them on reused content, no mismatch. Every verdict on the route was
  lane local, so the run cannot show a collision between keys; the key rests on the analyzers reading only the
  instructions, labels, continuation pc, debug commands and shader type, all covered by the fingerprint or fixed. Unit tests 2668 of 2679 (11 skipped),
  the repository gates, `PPSA06084 - Superliminal` playable-regression at 12 of 15 with the same failing gates as
  before, and `PPSA17221 - Minecraft` world route at 5.35 us per draw and 31.1 fps in the dense view (5.33 and 31.1
  before). One of four Minecraft runs since the staging change before it hung the GPU at world entry, cause open; see
  the sandbox title record. Arc A770 on Linux only.
- **Limit.** No drop or fps change is claimed: in a run before the change 334 ms of proofs in one second caused no
  drop, and later drops had under 10 ms of proof. Why the same code is rebuilt is not established; each
  rebuild still repeats the parse and the other per-program analyses.

## Frame generation from the presented image (2026-11-15, not buildable)

- **Question.** Whether the frame-generation component of the MIT-licensed FidelityFX SDK can raise the presented
  rate as a default-off option.
- **Read.** Its per-frame preparation takes the game's depth buffer and motion vectors, with camera near, far and
  field of view; the interpolation pass always runs the motion-vector pass, and optical flow on the colour only
  complements it (the component asserts both inputs). No colour-only mode was found. The component can run on application-owned images, without its
  swapchain wrapper. The fork's own readme names frame interpolation as the one feature it did not port to Linux.
- **Verdict.** The emulator sees neither which guest target holds motion vectors nor the camera; finding them means
  recognising one title's buffers, which the no-title-specific rule forbids. Not built. Even if it were, it would
  raise only the presented rate and add GPU work to scenes that are already GPU-bound.

## Library entries confirmed by several references (2026-11-15)

- **Scope.** Imports that installed titles name and Kyty did not register, where the published reference
  implementations agree on the contract. Each entry below is registered; an entry without a unit test says so.
  Whether a title run called any of them was not observed.
- **Added.**
  - `sceKernelChmod`, `chmod` and `rmdir` (009217843). chmod sets the host file's permission bits, so a later
    `fstat` reports them. Under the application mount it returns EPERM and leaves the bits alone (da2870fc7); one
    reference refuses there with that code and another does not, so the refusal is kept to protect the user's
    install, and the error code rests on one source.
  - `sceRtcFormatRFC3339` and `sceRtcParseRFC3339` (dda2197f8): centiseconds and `Z` or `±hh:mm`; parsing needs a
    zone, keeps six fraction digits and ignores trailing text.
  - `sceHttpUriEscape` (4f227bdff): percent-encodes every byte outside the unreserved set with upper-case hex; a
    query with a null output returns the size including the terminator.
  - The store dialog (six entries) and the web browser dialog (eight entries) (2b45fbbc5). With no store or browser
    in the emulator an opened dialog finishes at once as dismissed by the user, without a purchase; the store
    result returns 1, as two references agree.
  - Json arrays, objects and values the guest builds (24 members: constructors, copies, destructors, `push_back`,
    `size`, `back`, `empty`, `operator[]`, `clear`, assignment, `set`, `referArray`, `referObject`) (a16056c0b).
    Setting a value to the string, array or object type now gives it an empty container, as both references with
    the entry do, so it can be referred to and filled at once.
    Their containers are tracked by container, not by wrapper address, and released by the destructors, as two of
    three references do; object construction now writes only the 8-byte wrapper that two references agree on, not
    16 bytes. `referArray` and `referObject` on a value of another type fail: one reference returns null, another
    converts a null value.
  - `sceNetRecvfrom` and `sceNetGetsockname` in the net library, over the socket layer the POSIX names already used
    (505a72822).
  - `sceAudioInGetSilentState`: 0 while the host microphone feeds the port, 1 (no device) otherwise, invalid handle
    for an unknown or closed port (1a771ec8a). One reference returns a distinct code for an unused port.
  - `sceAjmBatchErrorDump` clears the caller's error record and returns 0 (1a771ec8a).
  - `sceNpCreateRequest` takes no parameters and returns ids from the counter the asynchronous form uses, never
    reused, as two references do; a third reuses freed slots (08eaccc79).
  - `sceLibcInternalHeapErrorReportForGame` logs the error and returns 0 (5c9a09c9c).
  - `sceKernelMtypeprotect` changes the protection only (493e292a4): the emulator keeps no memory type per range.
    The references disagree on a zero length and on what the type does.
  - `sceKernelSyncOnAddressWait32` and `sceKernelSyncOnAddressWait64` (6708adb94): no flags argument, an aligned
    32- or 64-bit value, a microsecond timeout through a pointer; a value that already differs returns 0, as two
    references do (a third returns EAGAIN). Titles import them from their bundled libc.
  - `scePadIsRemoteController` writes false for the local pad, after the handle check and a null check (db2ea235d).
    Not covered by a unit test.
  - `sceAjmDecAt9ParseConfigData` (b541e860f): channels, rate, frame and superframe samples per channel and the
    superframe size, from the decoder Kyty already opens. A config the decoder refuses (nonzero bits with no
    established contract) returns invalid parameter, where the references would parse it.
  - `sceHttp2GetMemoryPoolStats` writes the pool size the title passed and zero use, as the library keeps its state
    in host memory (154118a75). Not covered by a unit test.
  - `sceKernelCheckReachability` (bac2d2081, 993680943): invalid argument for null, name too long past 255 bytes,
    otherwise whether the path stats, which includes the entropy devices; every stat failure reports ENOENT, as two
    references do.
  - `sceGameLiveStreamingInitialize` returns 0 and `sceGameLiveStreamingGetCurrentStatus2` writes a zeroed 72-byte
    status with the invalid user id (43e05c32b). One reference also requires a 0x4000-byte heap and refuses the
    status before initialization; that rests on one source and is not applied. `sceGameLiveStreamingTerminate`
    returns 0 (3b007097e), as both references do after an initialization; `GetProgramInfo`, which the same titles
    import, appears in one reference only and is not done. Not covered by a unit test.
  - `sceHttpGetLastErrno` (e05608956): invalid value for a null output, otherwise it writes 0 and returns 0 for a live
    request, as two references do. One of them also returns invalid id for an unknown request and the other does
    not check, so an unknown id stops the emulator instead of answering. Not covered by a unit test.
  - NetCtl callbacks (35ca18e50): `sceNetCtlRegisterCallback` fills one of eight slots and returns its index,
    invalid address for a null function or output and callback max when full, and keeps Kyty's fault error for an
    output it cannot write, as a third reference does, where only one reports invalid address; `sceNetCtlUnregisterCallback` returns
    invalid id outside 0..7 and id not found for an empty slot; `sceNetCtlCheckCallback` calls each callback with
    IP obtained (3) or disconnected (1) on the first check after it registers and then only when the state changes,
    outside the registry lock. Two references agree on all of it; they differ on where the connection state comes
    from, and Kyty uses the same configured state `sceNetCtlGetState` reports. One reference also refuses every call
    before `sceNetCtlInit` and keeps a separate IPv6 table it delivers to; neither is applied, and
    `sceNetCtlRegisterCallbackV6` keeps its old single id. The third reference registers the same way but its check
    never calls a callback. In a 90 s console-logged run `PPSA17221 - Minecraft`
    registered one callback at 3.5 s and kept calling the check (412 calls) and `sceNetCtlGetInfo` to the end, with
    no stop or exception.
  - `sceImeParamInit` (3159341e9): zeroes the 0x60-byte open parameter and sets the invalid user id at its start;
    a null pointer is ignored. Not covered by a unit test.
  - `sceShareGetRunningStatus` writes 0, no share feature running, as two references do (e5da1d1b0). They differ on
    the error for a null status, so a null status stops the emulator instead of answering. Not covered by a unit
    test. `PPSA34971 - Hollow Knight Voidheart Edition`, an importer, printed no Share call in a 75 s console-logged
    run, and passed playable-regression at 11 of 15, interactive at 60 fps with a clean exit; its first error,
    `gfx_storage_frontier`, was not compared against a baseline.
- **Fixed in existing code.** Tick-to-date conversion counted tick 0 as 307 days after 0000-03-01 instead of 306,
  so every Rtc conversion from a tick reported the next calendar day (39a73af92).
  `sceAgcGetIsTrinityMode` takes a pointer and two references write `false` through it; Kyty returned 0 in a register
  and never wrote it, so the title read whatever byte was there (1b39cd18a). `sceNpCreateAsyncRequest` read through a
  null parameter; it now creates the request without it, as two references do (ed0c07646).
- **Existing entries left as they are.** Of the entries that only log and return a constant, the references agree on
  more only for these, each not applied:
  - The sanitizer replacement getters: two references return a zeroed static object where Kyty returns null; its
    size is not agreed, and the bundled libc of 31 titles runs with null today.
  - `sceSaveDataTerminate`: busy while slots are mounted, but one reference counts initializations and Kyty keeps none.
  - `sceSystemServiceHideSplashScreen`: two references hide a splash screen Kyty never shows.
  - `sceAgcSuspendPoint`: two references drain submitted GPU work; Kyty's entry does no GPU work on purpose.
  - The Np state callbacks (`sceNpCheckCallback`, `sceNpRegisterStateCallbackA`): two references agree that
    registration rejects a null or repeated callback and returns a positive id, and that the first check after it
    delivers the state once, but one always delivers signed out and the other delivers signed in for the configured
    user, so the delivered state is not agreed; the third reference returns 0 from both and delivers nothing. The UDS
    context registry, `scePlayGoTerminate` and
    `sceSystemServiceSetNoticeScreenSkipFlag`: state that no Kyty path reads yet, or callbacks with no state change to
    report while signed out. Voice is deferred with its family.
  The rest have extra behavior in one reference only.
- **Not done, references disagree.** `sce::Json::Value::serialize`: one reference writes doubles through
  `std::to_string` and escapes nothing; another truncates to six fraction digits in a legacy mode and escapes `/`
  and control bytes; the third has none. `sceHttpUriBuild` (option 0 behaviour, `//` without a scheme, default port
  omission, the error for a null element) and `sceImeDialogGetPanelSizeExtended` (a fixed 1920x1080 against a size
  computed from the parameters). The web browser result was taken from the reference that writes 1; another writes 0.
- **Excluded.** A leap second (`...:60Z`) in RFC 3339 parsing: one reference returns success and leaves the tick
  unchanged; Kyty keeps its invalid-second error.
- **Not done, references disagree.** The AMPR command-buffer entries `WaitOnAddress`, its
  `sceAmprMeasureCommandSizeWaitOnAddress`, `WriteCounterOnCompletion` and the three
  `WriteAddressFrom*CounterOnCompletion` forms: argument lists, bounds and packet layouts differ between
  all three references, and one records the counter writes as plain zero writes.
- **Not done, references disagree.**
  - `sceNpEntitlementAccessGenerateTransactionId`: one reference always reports signed out, another writes a
    counter string; the null error codes differ.
  - `sceSaveDataConvert`: the parameter layout after the source name and the validation differ, and one reference
    stops on the valid path.
  - `sceAgcJumpPatchSetTarget`: one reference overwrites the whole high-address dword, another keeps its upper 16
    bits; a bad packet is an error code in one and an exception in the other.
  - `sceSslGetMemoryPoolStats`: one source.
  - `sceNetCtlGetResult`: an error code against a host exception for an unknown event.
  - `sceNetGetMemoryPoolStats`: a 32-byte against a 24-byte result.
  - `sceNetResolverStartNtoaMultipleRecords`: which flags are accepted.
  - `sceHttpWaitRequest`: returns at once in one reference and blocks in another.
  - `sceHttpCreateRequestWithURL`: whether the method and URL are validated.
  - `sceNpAbortRequest`: always success against not found.
  - `sceNpUniversalDataSystemEventEstimateSize` and `EventToString`: constants against computed sizes, and whether
    the size includes the terminator.
  - The NpTrophy2 icon and group-info entries: the references agree only on a zero size; one returns not found and
    another throws.
  - `sceKernelGetPageTableStats`: the totals.
  - `sceKernelMemoryPoolCommit`: page against 64 KiB alignment.
  - `scePthreadCancel`: blocking or not.
  - `sceUltFinalize`: busy check.
  - `sceAppContentTemporaryDataFormat`: whether it clears the directory.
  - `sceConvertKeycodeGetImeKeyboardType`: a resolved against a fixed type.
  - `sceSystemServiceLoadExec`: the accepted path prefixes.
  - `sceKernelGetOpenPsId`: the identifier bytes.
  - `sceKernelGetCompiledSdkVersion`: one stub, and an offset into the process parameters from one source.
  - `mmap`: anonymous only against file mappings.
  - `sceAudioInHqOpen`: validated in one reference only.
  - `sceNpSessionSignalingCreateContext2`: one source, which ignores its output pointer.
- **Not done, needs Kyty state the references do not cover.** `sceNpCheckNpReachability` and
  `sceNpGetAccountLanguage2` return signed out in two references, but Kyty's configuration can sign the local
  user in, and no reference covers that case. `sceImeOpen`, `sceImeClose`, `sceImeGetPanelSize` and
  `sceImeSetTextGeometry` need the on-screen panel that Kyty does not implement (`sceImeSetText` already reports no
  open panel); an Open that succeeds without a panel would be a placeholder.
- **Agreed, deferred.** `sceKernelAddTimerEvent` (periodic, microseconds, clear on read) and
  `sceKernelAddHRTimerEvent` (one shot, `timespec`, EFAULT and EINVAL checks): two references agree, but the event
  queue has no deadline-driven wakeup, and the installed titles import them only from `fakelib/` modules, a directory
  Kyty does not load beside the executable. Whether a title loads those modules by path was not checked.
  `sceKernelMemoryPoolBatch`, `sceNgs2SystemGetInfo` and `sceAjmDecMp3ParseFrame`: the entry or result layout was read
  in one reference only.
- **Families compared, not done.**
  - Acm (six entries, imported by nine titles including `PPSA17221 - Minecraft` and `PPSA21567 - ASTRO BOT`): no
    reference runs the FFT, reverb or panner; batches complete at once with nothing computed, which would be a
    success placeholder. The context and batch error codes and the job builders' argument lists also differ.
    **Since done for the entries `PPSA38500 - Grand Theft Auto VI` imports** (see "Acm FFT and convolution
    reverb" below).
  - PNG and JPEG decoders: the references agree on the header fields, the decode return value and `Delete`, but not
    on the memory size the title must allocate or the handle `Create` writes into it, and they differ on palette
    alpha, the pitch errors and the JPEG pixel formats.
  - PNG and JPEG encoders: both implementing references encode, but the memory size, handle alignment and output
    fields differ.
  - Psml MFSR: one reference builds a dispatch packet, one returns not initialized, one zeroes the buffer; the
    packet sizes differ.
  - Font writing, string and character entries (25): the WritingLine and WritingInit layouts differ, and one entry
    exists in one reference only.
  - `sceVoiceWriteToIPort`: no reference delivers samples.
  - Share capture, current status, application-title content and SharePlay terminate entries: one source each.
- **Fixed: mutations under the application mount.** Opens with a write, append, create or truncate flag (which
  also covers libc `fopen` in a write mode), unlink, rename from or to it, mkdir, rmdir and chmod of a path whose
  lexically normal form is `/app0` or under `/app0/` return EPERM and leave the user's install untouched; reads are
  unchanged. One reference refuses every listed call with EPERM; the error code rests on that source, and the
  refusal itself on the package being a read-only mount on the console. The unit test
  `ApplicationMountRefusesEveryMutation` covers each call, a `..` path and an untouched sibling mount.
  `PPSA17221 - Minecraft` (12 of 15, 60 fps) and `PPSA21567 - ASTRO BOT` (11 of 15, interactive, clean exit, the
  same first error as before) were unchanged. Whether either run attempted such a write was not observed.
- **Verified.** Unit tests 2680 of 2691 (11 skipped) and the repository gates, on Linux, with the NetCtl
  fault code kept.
  `PPSA06084 - Superliminal`, which loads two modules importing the changed Json entries, passed playable-regression
  at 12 of 15 with the same three failing gates as before; whether the run called those entries was not observed.
  `PPSA17221 - Minecraft`, whose bundled libc imports the sized address waits, passed playable-regression at 12 of 15
  on 43e05c32b and again on 1b39cd18a, which also imports the Trinity query, and held 60 fps interactive; the three failing gates have no baseline, checkpoint or action route in
  that run's scratch. Whether the run called the waits was not observed.
  On a build of the tree committed as 3159341e9 (the binary is stamped 3b007097e, its parent), `PPSA09809 - OCTOPATH TRAVELER II`, which imports the live streaming and HTTP errno
  entries, reached interactive at about 55 fps on the engine splash after 34 s and exited cleanly, 11 of 15, and
  `PPSA21567 - ASTRO BOT`, which imports the Trinity query, rendered the studio logo interactive at 37 fps after 30 s
  and exited cleanly, 11 of 15. Both report `gfx_storage_frontier` as the first error. Earlier runs of OCTOPATH
  TRAVELER II recorded it too; for ASTRO BOT no earlier run summary was kept, so it was not compared against a
  baseline. The other failing gates are the same missing baseline, checkpoint and action route. Whether either run
  called the changed entries was not observed. On the build with the NetCtl fault code kept,
  `PPSA17221 - Minecraft` passed playable-regression at 12 of 15 with no runtime failure and held 60 fps. The
  sized address waits, `scePadIsRemoteController` and `sceKernelCheckReachability` print their names and did not
  appear in the 90 s console-logged run, so Minecraft did not call them in that time; `sceAgcGetIsTrinityMode` prints
  nothing, so that run says nothing about it.

## Shader instruction coverage against the RDNA2 ISA (2026-11-15)

- **Inventory.** The decoder was compared against the opcode tables of the RDNA2 ISA reference, per encoding.
  The counts were read from the parse switches and may be off by a few. About 400 documented forms are not
  decoded. The largest gaps are DS (about 35 of 123), MUBUF (26 of 75), MTBUF (the four `load_format` ops of 16),
  MIMG (about 29 of 130), FLAT and SCRATCH (none), and GLOBAL (loads only). VOP3 decodes 64 of its 114 native ops.
  On top of that count, 27 VOP1 ops translated in their VOP1 encoding stopped at decode in their VOP3 encoding.
- **What a missing form does.** `KYTY_NI` and `KYTY_UNKNOWN_OP` at decode, and a missing or refusing emitter at
  `ShaderSpirvGenerator.cpp`, all end in `EXIT`. A missing form therefore stops a strict run; it cannot draw wrong
  pixels. Completing coverage helps titles that stop; it is not a fix for a visual defect in a title that runs.
- **Run evidence.** The recorded agent runs were searched for shader stops. None stopped at decode. The 46 shader
  stops are emitter refusals of decoded forms (`SLoadDwordx4` in `PPSA03969 - F.I.S.T.` and `PPSA21567 - ASTRO BOT`,
  and single runs on `VMaxF32`, `VCvtF16F32`, `VMinF16`, `ImageStore` and others). All are dated 2026-10-31 or
  earlier, and emitter changes landed after them, so whether they still occur was not checked.
- **Added.** `v_xor3_b32`, `v_alignbit_b32`, `v_perm_b32`, `v_lerp_u8`, `v_mad_i32_i24`, `v_mad_u32_u16` and
  `v_mad_i32_i16` (VOP3), from the ISA descriptions. Their ISA entries name no input or output modifier, so an
  encoded one is refused by the emitter; `op_sel` stays refused at decode. The gfx10-only opcodes are refused on the
  earlier generation. The `v_perm_b32` byte numbering (selectors 0-3 name bytes of S1, 4-7 bytes of S0) follows the
  `{S0, S1}` pair convention of `v_alignbit_b32`. One independent emulator translation agrees on every selector
  range (0-7 bytes, 8-11 the sign of bit 15 or 31, 12 zero, 13 and above 0xff); that is one secondary source, not
  a hardware check.
- **Added: VOP3 forms of integer VOP1 ops.** `v_mov_b32`, `v_not_b32`, `v_bfrev_b32`, `v_ffbh_u32`, `v_ffbl_b32` and
  `v_ffbh_i32` in the VOP3 encoding decode to their VOP1 operation when no modifier is encoded, and stop at decode
  when one is. The other 21 of the 27 are F64 or float conversions and movrel forms; they are not added.
- **Verified.** `EmulatorShaderArithmetic.IntegerTernaryByteAndMultiplyAddContracts` runs the generated SPIR-V of
  each op on the CPU contract evaluator for pixel and compute stages, against references written from the ISA text,
  over edge values, every alignbit shift and 256 permute selector patterns. A hand-made wrong sign-bit position in
  the permute was caught. `IntegerTernaryRefusesEncodedModifiers` checks that an encoded `neg` or `clamp` stops the
  emitter (status 65) while the same word without it emits. `IntegerUnaryVop3FormsMatchTheirVop1Forms` compares the
  two encodings on the evaluator and checks that `neg` stops decode. Unit suite: 2684 passed, 11 skipped; the four
  gates pass. `PPSA21567 - ASTRO BOT` on `playable-regression` after the first batch: 11/15 gates, the same four
  failing as in the library record above, first error `gfx_storage_frontier`, interactive. Its 31 fps at 30 s and the
  34.6 fps of that record are single samples at different times and are not comparable. No title is known to execute
  the added ops, so they have no title evidence.
- **Integer clamp paths checked.** The ISA marks nine integer ops as saturating: `v_add_nc_u16`, `v_sub_nc_u16`,
  `v_mul_lo_u16`, `v_add_nc_i16`, `v_sub_nc_i16`, `v_mad_u16`, `v_mad_i16`, `v_add_nc_i32` and `v_sub_nc_i32`.
  The five Kyty translates refuse `clamp` (`Recompile_V16_XXX_VdstVsrc0Vsrc1`); the other four are not decoded. The
  generic three-source integer template (`Recompile_V_XXX_U32_VdstVsrc0Vsrc1Vsrc2`) ignores `clamp`, which is right
  only for ops whose ISA entries name no saturation.
- **Not checked.** ISA section 6.2 names negate and absolute value as VOP3 input modifiers and `ABS` as a
  floating-point absolute value, but does not say what they do on integer operands. `operand_load_uint` and the
  generic integer template drop both without refusing, so an integer op encoded with them runs without them; with
  no defined result to match, this stays as is. Checked against the ISA and found correct: `omod` is ignored under
  IEEE mode and with output denormals on, and otherwise flushes to +0 (section 6.2, matched by
  `FloatOutputModifier`); `V_RCP_IFLAG_F32` computes `1.0 / S0.f` like `V_RCP_F32` and differs only in the integer
  exception flag, which Kyty does not model; `s_waitcnt`, `s_waitcnt_depctr`, `s_inst_prefetch` and the
  immediate-form `s_barrier` entry have no effect on a sequential translation (the RDNA2 `s_barrier` decodes with no
  immediate and gets a real barrier). `s_trap` is skipped because a trap is not taken while `TRAP_EN` is 0 (ISA
  section 3.4, Status registers) and Kyty models no trap handler; the console's `TRAP_EN` state is not established,
  so the skip is Kyty's model, not a measured result. MUBUF and MTBUF flag bits: `Spirv::GenerateSource` passes
  every instruction through `ShaderInstructionLoweringPreconditions`, which refuses a buffer access with LDS (data
  returned to LDS), TFE (an extra status VGPR) or a reserved bit set, including the legacy ADDR64 bit; SLC and DLC
  are cache policies (ISA MUBUF field table), and GLC selects the returned value of an atomic and is a cache policy
  otherwise. No flag is dropped silently.
- **Fixed: `s_sendmsg` messages.** Every `s_sendmsg` was skipped, including GS output (type 2) and GS done (type 3),
  which carry the geometry stream. ISA section 12.5.1 lists save wave, stall wave gen, halt waves, ordered PS done
  and GS alloc req (4-7 and 9) as hardware signals; only those are skipped now, and every other type stops the
  SPIR-V translation. The NGG passthrough proof and the geometry-wave classifier already accepted type 9 alone. Only
  two titles ran with this filter, for 30 s each; a later `s_sendmsg` stop on another title is this filter
  refusing a message, not a new defect. The geometry translator version stays at 98: those modules are transport
  shaders the host builds for a pixel shader, not translated guest instructions. A local count over a cold translation of `PPSA17221 - Minecraft` and `PPSA21567 - ASTRO BOT` found
  only type 9 in either title, and `s_trap 1` in Astro. `EmulatorShaderArithmetic.SendmsgDropsOnlyMessagesWithoutShaderEffect`
  covers types 9 and 7 (skipped) and GS emit, GS done and type 8 (refused).
- **Translator version 217.** The NaN result of `v_cmp_neq_f16`, inline floats in 64-bit integer sources and
  sign-extended literals in `s_ashr_i64` and `s_bfe_i64` change shaders that already translated, so the version is
  raised to drop the cached modules. The title runs quoted above for those fixes ran on version 216 with a warm
  shared cache, so they loaded modules from older translators; they show no regression only. Cold runs with private
  caches on the build that has all of these fixes: Minecraft interactive at 60 fps at 29.3 s, Astro interactive at
  42.8 fps at 30.3 s, the same gates failing as before. On the committed version 217 build, with the shared cache
  cold: Minecraft child exit 0, no first error, interactive, 54.6-60 fps at 28.7-29.4 s, `visual_compare`,
  `scene_checkpoint` and `action_response` failing; Astro child exit 0, no first error, interactive, 40.2-41.5 fps
  at 30.0-30.7 s, the same three failing (one sample; earlier runs on this branch had `no_runtime_failure` fail
  with `gfx_storage_frontier`). Neither log names a refused form.
- **Observed stop rechecked.** `PPSA03969 - F.I.S.T.` ran 167 s on `playable-regression` with exit 0 and no
  `SLoadDwordx4` refusal, interactive at 9 fps. The stop was intermittent, so one clean run does not close it. Both
  title runs above used the binary of the first batch; the second batch and `PPSA17221 - Minecraft` had no title
  run. The 9 fps is one sample of one run and is not compared with any recorded figure.
- **Fixed: compare semantics and decode.**
  - `V_CMP_NEQ_F16` is `!(S0 == S1)` in the ISA, true on a NaN input. It was emitted as an ordered not-equal
    (`OpFOrdNotEqual`), false on NaN, so a lane comparing a NaN got the opposite mask bit. It now uses
    `OpFUnordNotEqual`, like the F32 form.
  - Every VOP3 `V_CMP_*_F64` sized only src0 as a register pair, so a VGPR src1 stopped the emitter (status 65).
    Both sources are now pairs.
  - `V_CMP_NEQ_F64` and `V_CMPX_NEQ_F16` were decoded with no emitter; they now use their sibling emitters.
  - `EmulatorShaderArithmetic.HalfNotEqualComparesAreUnordered` evaluates NEQ and CMPX_NEQ on F16 with equal,
    different and NaN inputs and LG_F16 with a NaN, and emits and validates NEQ_F64; the evaluator holds no doubles,
    so F64 results are not evaluated. Restoring the ordered op makes it fail. The evaluator gained
    `OpFUnordNotEqual`, `OpCompositeConstruct` and a one-lane `OpGroupNonUniformBallot`.
  - Unit suite: 2685 passed, 11 skipped; the four gates pass. `PPSA21567 - ASTRO BOT` on `playable-regression`
    after the fix: 11/15 gates, the same four failing, first error `gfx_storage_frontier`, interactive, 31.4 fps at
    29.6 s (one sample, not a speed claim). No title is known to run these compares on a NaN, so there is no visual
    before and after.
- **Fixed: 64-bit float sources.**
  - The instruction dump (`ShaderDebug.cpp`, `operand_to_str`) stopped on any constant not sized 0, but the decoder
    sizes a constant feeding a 64-bit source as 2. Every F64 op or 64-bit compare taking an inline or literal
    constant therefore ended the run. The dump now accepts size 2.
  - `operand_load_uint` gave a 64-bit constant the 32-bit float bits as its low word and zero (or all ones for a
    negative integer) as its high word, so inline 1.0 read as a tiny denormal. ISA section 6.2: an inline float is
    the double of that value (1/(2*PI) is `0x3fc45f306dc9c882`), an inline integer is sign extended, and a 32-bit
    literal is the high word with a zero low word. It also dropped `abs` and `neg` with a warning.
    `operand_load_f64_word` now loads every source word of the seven F64 emitters (compares, conversions, unary,
    fract) with that expansion and with `abs`/`neg` on bit 31 of the high word.
  - `v_cvt_f32_f64` and `v_cvt_f64_f32` emitted `OpConvertFToF`, which SPIR-V does not define, so they never
    assembled; they now use `OpFConvert`.
  - `EmulatorShaderArithmetic.F64SourcesExpandConstantsAndApplySignModifiers` runs `V_CMP_EQ_F64` on the evaluator
    with two VGPR pairs, inline 1.0, 1/(2*PI), an inline integer, a literal, `neg` on a constant and `abs` on a VGPR,
    and both conversions with a literal, 1/(2*PI) and 1.5. The evaluator gained double compares and `OpFConvert`.
    Putting the literal back in the low word makes it fail. Unit suite: 2686 passed, 11 skipped; the four gates pass.
  - `PPSA21567 - ASTRO BOT` after these fixes: 11/15 gates, the same four failing, first error
    `gfx_storage_frontier`, interactive, 33.6 fps at 29.6 s (one sample). `PPSA17221 - Minecraft`: child exit 0, no
    first error, interactive, 60 fps at 30.5 s; `visual_compare`, `scene_checkpoint` and `action_response` fail. No
    earlier run of this binary set exists to compare those gates against. No title is known to run F64 code.
  - Fixed: integer 64-bit sources. `operand_load_uint` now gives an inline float in any 64-bit source its double
    encoding (`s_mov_b64` with inline 1.0 read the float bits). The only signed 64-bit sources emitted are the first
    operands of `s_ashr_i64` and `s_bfe_i64`; `operand_load_i64_word` sign extends a literal there, where the
    unsigned path zero extended it. Both ops also refused any constant second operand, because the decoder sizes a
    constant 0 and they demanded 1; they now accept it. The dump printed no 64-bit inline float
    (`operand_array_to_str`) and no longer asserts a constant's size. Signed 64-bit vector compares have no
    emitter and stop the title. `EmulatorShaderArithmetic.Int64SourcesExpandConstantsBySignedness` covers both
    ops with positive and negative literals, an inline shift and a literal control word, and `s_mov_b64` with
    inline 1.0 and a literal; zero extending the literal again makes it fail. Unit suite: 2687 passed, 11 skipped;
    the four gates pass. Re-run on that build: `PPSA21567 - ASTRO BOT` 11/15, the same four failing, first error
    `gfx_storage_frontier`, interactive, 33.0 fps at 30.4 s; `PPSA17221 - Minecraft` child exit 0, no first error,
    interactive, 60 fps at 29.5 s, the same three gates failing. Neither title is known to run this code, so the
    runs show no regression only; the evaluator tests verify the fixes.
- **Fixed: VOPC compare decode.** The VOPC and VOP3 compare opcodes are the same numbers, but VOPC refused 42
  that VOP3 already translated: the F64 compares, CMPX F, O, U and TRU on F32, CMPX on I16 and U16, and the F16 F,
  O, U, TRU and CMPX N forms. VOPC now decodes them to the same instructions, with a VGPR pair for the F64 `vsrc1`.
  A 64-bit compare with SDWA or DPP stops the title, since those select 32-bit lanes; this covers the U64 compares
  too, which VOPC accepted with SDWA before. A local sweep of the 42 through parse and emit found 38 emitting. The
  other four, O and U on F16 and F64, failed in either encoding: their dispatch entries hold a four-line predicate,
  but the special-compare emitters used only the first line, so `%t2` was never defined and the module did not
  assemble. Both emitters now take every line. `EmulatorShaderArithmetic.VopcComparesMatchTheirVop3Translation`
  evaluates one case per family through VOPC: O and U on F16 and F64 with a NaN, CMPX U on F32, CMPX LT on I16 and
  U16, and CMPX NEQ on F16 with a NaN, reading VCC or EXEC; the F64 test runs the VOPC equal and less-than forms.
  The evaluator's `OpIsNan` and `OpIsInf` read a double operand as a float until this change. Unit suite: 2688
  passed; the four gates pass. `PPSA21567 - ASTRO BOT`: 11/15, the same four failing, first error
  `gfx_storage_frontier`, interactive at 40-46 fps from 26 to 30.3 s; the last sample, at the stop, is a loading
  screen. `PPSA17221 - Minecraft`: child exit 0, no first error, interactive, 57.8 fps at 29.7 s, the same three
  gates failing. Neither log names a refused form. No title is known to run these compares.
- **VOP3 opcode sweep.** Each VOP3 opcode 0-0x3ff was parsed and emitted with three VGPR sources in separate child
  processes (local only, not committed). 45 parse, 40 of them emit. Of the five that parse but stop the emitter,
  0x100, 0x101, 0x128 and 0x12A need an SGPR mask in src2, so a VGPR there is an invalid encoding, not a defect.
  0x341 decoded as `VMadF16`, which the emitter refused; the RDNA2 opcode table lists no 833 at all, and no
  reference tree checked maps it. It now decodes as an unknown opcode. The 979 that do not parse include encodings
  this shape does not fit, so the sweep is no full list of missing forms.
- **Fixed: remaining compares and 16-bit mad.**
  - Now translated in both encodings: `V_CMPX_*_F64` (every predicate, O and U through the NaN emitter), CMPX O and
    U on F16, the F and T forms of CMPX on F16, F32, F64, I32, U32, I64 and U64, `V_CMP_{F,LT,EQ,LE,GT,NE,GE,T}_I64`
    and `V_CMPX_*_I64`/`_U64`. A CMPX stores the lane bit ANDed with EXEC to EXEC and leaves VCC alone (ISA, and
    three reference trees agree). A signed 64-bit compare takes the high words signed and the low words unsigned.
    Literal sources follow ISA 6.2: sign extended for the signed forms, zero extended for the unsigned ones; an
    inline float is its double encoding.
  - The list item "v_mad_f16" was not a real gap: 0x341 is not an opcode (above). The real 16-bit mad gaps were
    `v_mad_u16` (VOP3 832, decoded under the wrong name) and `v_mad_i16` (862). Both compute
    `D.16 = S0.16 * S1.16 + S2.16`; OPSEL[2:0] pick the source halves, OPSEL[3] the destination half, and the other
    half is kept. Clamp (saturation) is refused.
  - `EmulatorShaderArithmetic.CmpxAnd64BitComparesWriteTheirMask` evaluates both encodings with VCC preloaded to a
    sentinel: CMPX F64 LG against NEQ on a NaN, O and U on NaN, EXEC zero staying zero; CMPX O/U/F/TRU on F16;
    LT_I64 of -1 and 1 against LT_U64, a high word of 0x80000000, a literal 0xffffffff against EQ_I64 and EQ_U64,
    and the F/T forms. `Mad16WritesTheSelectedHalf` covers both mads, each OPSEL bit and the kept half; clamp and
    0x341 must stop with status 65. Comparing the high words unsigned, or the low words signed, makes the first
    test fail.
  - Output of compares and 16-bit ops that already translated is unchanged: SPIR-V of ten VOPC and two VOP3
    compares, and of twelve VOP3 16-bit ops at six OPSEL values in both stages, matched before and after (the 16-bit
    ops differ by blank lines only). The translator version stays 217.
  - Unit suite: 2691 passed; the four gates pass. No title is known to run these forms (each one stopped the title
    before), so the title runs below show no regression only.
- **Fixed: vertex-front storage frontier.** `PPSA21567 - ASTRO BOT` raised `gfx_storage_frontier` in five of five
  private-cache runs before the fix, at 29-50 s; earlier shared-cache runs on this branch were mixed, some clean
  (above). The event detail (`a=unknown src=metadata r=code_unavailable n=2 sg=16 st=276 f=5
  ds=204`) and a local probe placed it in the fused vertex front (vertex and the compute front variant): the front
  code reads that V# raw, but not only with dword loads. The by-address proof (`ShaderProveFrontStorageReads`,
  `Shader.cpp`) declined it, as it should, and then restored the metadata evidence, so the binding stayed unknown and
  the typed descriptor check reported it on every draw. The proof now keeps the access the front code decodes (raw,
  typed or mixed), unless the use does not decode, is indirect, or the front redefines the register; the
  by-address choice is computed later from the same fields and is unchanged. Only the raw case was observed; typed
  and mixed follow the same rule, and no title is known to exercise them. The translator and the shader id do not
  read the access, and every other reader of it also requires the program code or scalar or guarded-load flags that
  the front proof does not set, so the buffer binds and translates as before: no visual or frame-rate change is
  expected, and none was measured. One run per title after the fix. The same message class on `PPSA09809 - OCTOPATH TRAVELER II`
  (`st=8 f=64` at 20.6 s, above) was re-run later and is not covered by this fix ("typed storage read only by format loads",
  below). No unit test covers the non-extended part of the front proof; one was not added because the fix only stops
  discarding evidence the analysis already tests (the extended part has one, below). After the fix, Astro (private cache, warm): child exit 0, no first error,
  `no_runtime_failure` passes, `visual_compare`, `scene_checkpoint` and `action_response` fail as before, 37-44 fps
  from 15 to 28 s like the run before it. `PPSA17221 - Minecraft`: child exit 0, no first error, the same three
  failing, 60 fps. `playable-regression` now keeps the first error's message in `timeline.json`.
- **Fixed: float class compares.** `v_cmp_class_f16`, `v_cmp_class_f64` and `v_cmpx_class_f16/f32/f64`
  (VOPC 0x8F, 0xA8, 0x9F, 0x98 and 0xB8, and their VOP3 forms) decoded to nothing and stopped the title. One
  emitter now covers the three widths: F16 classifies the low half, F64 takes sign, exponent and quiet bit from the
  high word and adds the low word's fraction bits, and a `v_cmpx` writes the lane bit ANDed with EXEC to EXEC and
  leaves VCC alone. SDWA is accepted only on the F32 form; an F16 inline float source is refused, because the
  integer load does not produce its half encoding. The `v_cmp_class_f32` output is unchanged (eight VOPC and VOP3
  cases compared before and after), so the translator version stays. Unit tests evaluate every class bit on both
  stages and both encodings, the F64 constant forms and the F16 refusal, and fail when the low word or the EXEC
  store is removed. No installed title is shown to use the new forms; a cold private-cache Astro run (exit 0, no
  first error, 53-60 fps at the end) shows only that the F32 path did not regress.
- **Fixed: typed storage read only by format loads.** `PPSA09809 - OCTOPATH TRAVELER II` raised
  `gfx_storage_frontier` at 6.5 s (`a=typed r=none c=1 x=1 sg=8 u=1 st=2 f=11 ds=004`, an R16_UINT V# that the
  code reads with `BUFFER_LOAD_FORMAT`). It did not come from the vertex-front fix: the same run with that change
  reverted raised the identical event. The bind-time typed check (`ShaderGen5StorageDescriptorSupported`) accepted
  only 32-bit one- and four-component formats, while both format-load lowerings decode every table-47 format and
  the DST_SEL (`gen5_buffer_format_decode`, `ShaderSpirvBufferFormat.cpp`). Storage analysis now records
  `format_loads_only` when every consumer of the V# is a format load, with no format store, unknown instruction or
  indirect use, and the bind accepts such a V# in any decodable format. A V# written by `BUFFER_STORE_FORMAT` keeps
  the 32-bit rule, since the store helpers encode 32-bit elements only, and discovery without code is unchanged.
  The frontier never stopped the bind, so binding and translation are unchanged; only the false event goes. The
  16-bit decode was checked by reading the generated function, not by evaluating it. After the fix, OCTOPATH
  (private cache): exit 0, 60 fps, and the first event is now `a=unknown r=code_unavailable c=0 sg=40 sl=6 st=4
  f=29 ds=22c` at 22.8 s (19.6 s in a repeat), fixed below ("extended V# read through a lane spill"). Minecraft
  (warm private cache): exit 0, no first error, 60 fps.
- **Fixed: extended V# read through a lane spill.** The OCTOPATH event above came from extended user-data row
  `start=40` (EUD dwords 24-27) of two vertex programs. `ShaderProveFrontStorageReads` (`Shader.cpp`) skipped
  extended rows, and the dynamic scalar-load mapping, which classifies the sibling extended rows, declined this one:
  the front loads the V# with `s_load_dwordx4 s[0:3]`, parks the four words in lanes 0-3 of a VGPR with
  `v_writelane`, reuses s[0:3] for another V#, restores the words with `v_readlane` and reads them with one
  `buffer_load_format_xy`. The mapping stops at the first non-consumer read of the destination, so no record covers
  the row, and the binding stayed unknown with no code, which the bind-time typed check reported on every draw. The
  SPIR-V was already right: the static row fills the loaded words, and the format-load lowering takes slot, stride
  and format from the restored SGPR values. `ShaderEudDescriptorReadOnlyByFormatLoads` (`ShaderResources.cpp`) now
  follows each word through SGPRs and static spill lanes and proves the row typed and read only by format loads
  when every EUD load that reaches it loads exactly its four dwords, no other instruction reads the EUD pointer,
  every SGPR reader is a whole-V# format load, a parked lane is read only by a `v_readlane` of a constant lane, no
  word lives in two SGPRs or two lanes at once, and the V# is dead before any branch (reaching `s_endpgm` with it
  live is accepted). Anything else leaves the row unknown, as before. A record was not added for it: a record claims every
  read of its destination until the last consumer, and here s[0:3] carries another V# inside that window. The
  access is not part of the shader id and the translator does not read it, so only the false event goes. A unit test
  covers the proof and its refusals (lane refilled, spill VGPR rewritten or read as vector data, partial readback, a
  word in two SGPRs, store and raw consumers, a load covering part of the V#, a copied pointer, a branch while live)
  and the live `s_endpgm` case; disabling the two-SGPR refusal or the pointer check makes it fail. After the fix,
  OCTOPATH (private cache, on the final code): no first error and
  `no_runtime_failure` passes; the gates without a reference (`scene_checkpoint`, `action_response`,
  `visual_compare`) fail as before, 60 fps. The recorded `st=8 f=64 ds=22c` event (same title, same 20.6 s window,
  same metadata/no-code shape) did not occur: the run passes that window and keeps no first error at all. Whether it
  was another descriptor of the same row is not established; other routes were not run. Re-run on 2026-11-16 on the
  populated-page query change, no input, 45 s at 60 fps (passes the 20.6 s window): `kyty_agent last-error` at
  about 40 s reports no error event (the agent ring holds 512 events and is scanned for the newest error), so the
  event did not recur in a second run on later code. A third run of the same shape read the whole ring with
  `kyty_agent events --last 512`: 50 events in 42 s (49 info, 1 present), no error, so nothing was evicted. Not reproduced is not fixed: the cause of the original
  event is unknown, and only the no-input boot route has been run. On the final code, Astro and Minecraft (warm
  private caches): no first error, `no_runtime_failure` passes, the three gates without a reference fail as before;
  no frame-rate claim (scenes differ between runs). On an earlier revision of the proof, one of two Minecraft runs
  had the scripted tap land in the loading stall and failed the input gates; the repeat and the final-code run
  passed them. The same program also restores lanes 8-11 (EUD
  dwords 36-39) into s[0:3] for an `image_sample_lz` sampler; it raises no event. Reading the code: the
  `image_sample_lz` lowering indexes the sampler array with the restored SGPR value, which the EUD load fills from
  the static row mapped there, and a bounded probe showed that row is an extended sampler (`start=52`); the value
  was not evaluated at run time. The static lookup (`ShaderFindImageSamplerDescriptor`, `ShaderResources.cpp`)
  matches by register, dynamic records, scalar copies and constant samplers, none of which follows a lane
  readback, so the same probe saw it return -1 for that sample (pc 572,
  `s[0:3]`, texture 2, in the code the sampled-texture association pass scans). That pass
  (`ShaderAssociateSampledTextureSamplers`, `ShaderResources.cpp`) builds `sampler_indices_mask`, which
  `ShouldUseGen5Srgb` (`GraphicsRenderBind.cpp`) reads to choose the texture's sRGB view, so texture 2 binds with
  mask 0 and the default gamma. Here the probe printed every sampler of that bind and none sets force or skip
  degamma, so the choice for that texture (format 77) was the default either way; it would bind the wrong view when
  a sampler that reaches a sample only through a lane readback sets either bit. The gradient and gather-compare
  lowerings (`ShaderSpirvImage.cpp`) refuse a sample whose sampler resolves to -1; neither is on this path.
- **Fixed: samplers restored from lanes and read through a shifted EUD pointer (c3b4c6d5d, translator 218).** The
  image-descriptor copy flow (`ShaderImageDescriptorAnalysis.cpp`) now tracks up to 32 parked lanes: a
  `v_writelane` of a constant lane parks the SGPR's origin, a `v_readlane` of the same lane restores it, and any
  other VGPR write drops the lanes of that VGPR. A second defect sat on the same sample: the flow placed the EUD
  pointer at the unshifted `extended.start_register`, while that row, like every other, is relative to the
  user-data base; the sampler came from a scalar load through the shifted pointer and was not matched either.
  Both feed `copied_image_descriptors`. Verified: in the same scene texture 2 now resolves its sampler (mask 0x4)
  and no sample leaves the association pass unresolved; the role-playing title, the robot platformer and the
  sandbox title (the sandbox title's GPU hang is the open driver defect in `docs/titles/sandbox.md`) reach their
  usual states with no first error; unit 2696/2696 and the four CTest gates pass. Two unit tests cover the lane
  restore (with rewrite and dynamic-lane negatives) and the shifted pointer.
- **Which installed titles reach it (2026-11-16, Arc A770, local probe that compares the copy flow with and without
  the two changes).** A 50 s boot without input of every installed title: only `PPSA06084 - Superliminal` gains a
  resolution (pc 552, sampler 3, base 0, the lane path); the role-playing title is the known case. A bind-time
  print of every Superliminal texture whose sampler mask includes sampler 3 (not limited to the pc 552 shader,
  capped at 40 lines, with and without the change) showed formats 130, 50 and 56 and sampler 3 with neither force
  nor skip degamma, choosing the default view in every line; so the change is latent there in the printed binds.
  A 120 s run on the final binary with cross pressed every 3 s (no recorded route exists; the scene reached was not
  checked) ran to the time limit without a stop and mostly at the 60 fps limit.
  Limits: boot scenes only, ten titles stopped early, and the probe reports only gained resolutions, not lost ones.
- **Early stops seen in the same sweep, not caused by this change.** `PPSA03355 - Hades` stops at about 5 s of
  boot in about half of the runs (exit 139), with the old copy flow as well: the guest's `memcpy` writes
  0x1cd0-0x1ef0 bytes to a null-based destination (fault 0x40 or 0x1dc0, return address 0x900308059 in the guest in
  every report). A probe at the out-of-space return of the core allocator (`MSpace.cpp`) printed nothing; the
  null-mspace returns of the Libc wrappers (`LibCInternal.cpp`, `LibCStandard.cpp`), the size-above-32-bit returns
  and the calloc overflow returns were not probed. When it passes the boot it holds 60 fps at the 60 fps limit.
  A later probe on every null return of the core allocator and of the Libc allocation, mspace and standard
  wrappers (51 sites, three lines each) printed nothing before a crash of the same shape (write at 0x40, 0x1f00
  bytes, base register zero; one crash in two runs); no site fired in those runs, so that it would print was not
  shown by a hand case. With Debug console logging 3 of 3 runs of 20 s survived (at a 50 % rate that happens
  one time in eight, so timing is suspected, not shown). Not probed: `LibC.cpp` and the kernel memory-mapping
  calls. The guest code before the return address (main image, read locally, not recorded) is a row-by-row copy
  loop: the destination is a base plus row times pitch plus an offset, and the base is the first field of a
  structure that an internal guest function returns through an out-parameter just before the loop. That function
  allocates the structure with `posix_memalign` (relocation slot 0x8c), zeroes it, asks the guest's own texture
  allocator for the memory and, when that allocator returns an error, logs a texture allocation failure and leaves
  the base at zero; the copy then writes through it. A crash report with memory windows shows that structure zero,
  as the error path leaves it, so the earlier reading "a consumer ran before its producer" is excluded. Three crash
  reports read back the request from the caller's stack: sizes 0x219b00, 0x292e00 and 0x400000, the same pool
  selector, no flags, so the request is valid and the failing size varies. The allocator's error codes are Vulkan
  result values (-2 out of device memory, -1000011001 validation failed), and a local crash-handler probe read its
  four pool globals: all are set (non-null); the selected pool's header holds the fields 3, 0x10000000 (256 MiB), 0
  and 2, read as memory type, block size, minimum and maximum block count (layout inferred, not shown). A local
  probe on every result of the kernel direct and flexible memory calls (allocate, map, batch map, reserve; shown to
  print by a hand case that logged the successful calls) printed no error before the crash, so the failing request
  never reached a kernel reservation. With timestamps, four runs of 20 s (none crashed) create three pools at
  3.6-3.7 s (256 MiB, 3 GiB, 64 MiB) and add 256 MiB blocks at 4.6-4.8 s, 5.0-5.2 s and, in some runs, 5.4 s,
  through a callback registered at allocator creation; the crashes come at 5-6 s, inside that growth window. Which
  pool each 256 MiB block belongs to was read from a later crash report with the pool dumped: the selected pool
  holds 2 blocks of 256 MiB, the maximum its header gives, and its first block (mapped at the first growth address) carries about
  2400 allocations with about 0.5 MiB free, so the pool is full, not refusing to grow. A local sampler (every
  100 ms, reading the pool's block list and each block's free total) shows, in one surviving and one crashing run:
  from about 3.8 s the first block keeps about 88 MiB free; at 4.5-5.4 s, while the title loads, transient
  allocations fill both blocks and are freed again within 100 ms (free space swings between about 0.3 MiB and
  the whole block), and the crashing run fails at that point with 0.7 MiB and 54 MiB free; after 5.5 s the pool
  stays at its idle level. In the same window the GPU labels Kyty completes drop from about 60 to 14-20 per
  100 ms. Reading: the pool holds data in flight, likely upload memory released when the GPU finishes with it, so
  the amount alive depends on how fast Kyty completes that GPU work; this link is not shown (no run has moved the
  crash rate by changing GPU completion), and the guest's release condition was not read. Rates seen: 1 crash in 4,
  4 in 4 with the sampler at 200 ms, 3 in 4 and 1 in 3 with it at 100 ms, so the probe itself changes timing.
  Where the command-processor time goes in that window (2026-11-16, local timers, 100 ms buckets, one run each):
  the largest cost is 3 indexed draws (`DRAW_INDEX_OFFSET_2`, 6 indices) per 100 ms taking 10-120 ms each; in the
  draws that open physical windows all of it is the guest-device-address preparation, in its residency phase (three
  other slow draws per run spent 7-12 ms in descriptor and index setup instead, and some 100 ms buckets hold
  command time outside any slow draw, which includes waits). Each window-opening draw opens one
  or more 64 MiB physical windows, and the export (pin and `udmabuf` creation) took 8-16 ms per window whose pages
  the guest had not written, against 0.3-0.9 ms for the device import; the rest, about 3 ms per preparation, is
  the populated-page query over a 2.6-2.9 GiB span not yet imported. A run's 31 windows cost about 160 ms of
  export, about 80 ms of it in the first preparation (100 ms in all). GPU labels fire 0.4 ms after the command processor creates
  them when it is idle; in the buckets with an expensive draw the longest delay equals that draw's command time
  (65.0 against 65.1 ms, 76.4 against 76.5, 88.4 against 88.5), so the delay is the command-thread stall, not GPU
  completion. Between those draws the guest submits few labels (2-9 per 100 ms) while the command thread is idle,
  so the low label rate is not only the stall. Joined on the command thread's own 100 ms clock over seven runs (four crashed), every pool
  low under 20 MiB free lies in a bucket with a stall of 23-99 ms or right after one, and three crashes come
  within 100 ms after a 64-152 ms stall; but the surviving runs also fall to 1-5 MiB free right after stalls of
  74-84 ms. The 5 ms pool sampler prints nothing during any stall of 50 ms or more after 4.5 s (ten stalls in seven
  runs: gaps of 65-153 ms, each about the stall's length), so the guest's allocations pause while the command
  thread stalls and resume after it: a stall delays the bursts but does not raise the peak. Command-thread latency
  is therefore excluded as the cause of the full pool. A prepopulation arm (`fallocate` of the
  physical range inside the first export) is not evidence either way: it put a 590-740 ms stall into the loading
  window and moved the per-preparation cost into the unpopulated-span search (16 ms).
  What the title does while the command thread is idle (same day, three more runs): presented frames fall from
  4-7 per 100 ms at 4.3-4.5 s to 0-2 per 100 ms through 5.6 s, with 1-8 command-buffer submissions per 100 ms
  after 4.6 s;
  guest `read`/`pread` calls total 3 ms and 5 MiB in the whole window, too little to feed bursts of hundreds of
  MiB, so the title loads through a path not timed here. `kyty_agent
  threads` shows the guest's main thread in no tracked wait at every sample from 3.9 to 6.1 s, as are three or
  four other guest threads, and the rest on condition variables or semaphores. Per-thread host counters
  over 0.3 s samples at 4.8-5.1 s show three threads at a full core of user time each and two threads taking
  55,000-128,000 minor page faults with 100-180 ms of system time, that is populating 4 KiB pages of shared
  memory; which of these are guest and which are Kyty threads was not mapped (host thread names are not set),
  and the page-fault cost is the open lead in "Huge pages for direct memory".
  Two arms that import every window of a physical range ahead (temporary, three runs) are not evidence either
  way: importing at the first preparation put a 1.1 s stall just before the bursts (both runs crashed), and
  importing when the range is registered moved 65-125 ms per 256 MiB block onto the guest's mapping thread and
  left 26-29 ms per block in the populated-page query on the command thread (one run, survived). The guest's
  settings for this pool (read from its code): the renderer's initialisation creates it with memory type 3, block
  size from a field of the settings structure its only caller passes in (immediate default 0xfc0000) and maximum
  block count from another field (immediate default 4), and that caller fills the two fields with the immediates
  0x10000000 and 2 just before the call. The capacity is the title's own constant, not a value Kyty returns, so
  the pool's peak under Kyty is higher than the title was built for. With host thread names set from guest thread
  ids (temporary, one run), the guest's main thread and two other guest threads each use a full core of user time
  with no page faults through the loading window, and the main thread keeps doing so in gameplay at 60 fps, which
  reads as a spin wait; three other guest threads take 30,000-120,000 minor page faults per 0.3 s with 30-60 %
  of their time in the kernel. Later the same day: stack samples of the main thread (five of five during loading)
  land in the TSC read of the title's own event loop, which polls the user-service event queue, the save-data
  dialog status and the TSC, none of which sleeps; its two indirect calls are a fixed-step update (it accumulates
  the elapsed time and advances in fixed steps, skipping a step while more than one frame is queued) and an
  empty function, so nothing in the loop is meant to block and the spin is the title's own event pump. The faults are first touches of Kyty's shared guest-memory backing: the process's shared resident
  set grows from 0.4 to 2.9 GB between 4.6 and 5.6 s while anonymous memory stays at 0.37 GB. The failing
  request, read from the stack frame of the upload routine in 30 crash reports, is 1.4-4 MiB (9 of them exactly
  4 MiB) against the pool's two 256 MiB blocks, so the pool fails when it is almost entirely in use, not on an
  oversized request. The failing call is the title's resource creation, which takes this pool for three of its
  resource kinds and logs and leaves a null base when the allocation fails; the upload routine calls it with its
  own byte size (arithmetic on pitch, height and format tables, no import in between), copies rows into the
  result and queues a command that owns the object, which fits a transient upload buffer rather than a resident
  texture. Capacity and request size are therefore both the title's; what differs under Kyty is how many of
  these buffers are alive at the peak. The command goes to the renderer's own thread on a mutex and
  condition-variable queue, and the loader waits until the queue's completed sequence reaches its command. The
  renderer thread advances a slot index modulo a slot count, and for the new slot reads a 64-bit value through a
  pointer and compares it with the value it expects; while the value is lower it spins with pause instructions,
  and only then frees the objects held for that slot back to the pool and publishes the slot's sequence as
  completed. The value is a memory label of the kind the title's command buffers write at end of pipe, so the
  release is gated on a value Kyty's GPU emulation produces, and the label latency measured earlier (0.4 ms idle,
  as long as the stall otherwise) is the latency of this release. Not shown: that the label is written by an
  end-of-pipe event in Kyty's queue (its address was not traced to a packet), and that the extra latency raises
  the peak past the pool (earlier pool samples did not line up with stalls). The import table also has 78
  entries whose names were not resolved, so the absence of an event-queue or flip wait elsewhere is not
  established. Measured later the same day (temporary sampler reading the gate's record every 5 ms, one run
  that crashed): the queue has two slots whose labels sit in one guest page; the renderer was behind its label
  for 0-5 ms per 100 ms through the whole loading window, and in the last 300 ms before the crash, while the
  pool's second block drained from 256 MiB to under 12 MiB, the command processor was idle (0.0-0.1 ms of packet
  work per 100 ms) and the slot advanced 0-3 times per 100 ms. The label gate is therefore not what holds the
  release back. The renderer function is not a dedicated thread: the title hands it to its own job system as a
  job (or calls it inline when the queue is in synchronous mode), so its pace is that of a job worker; two
  samples of the job workers that use a full core showed them in file opens, sleeps, timed condition waits,
  formatting and mutex calls, not in the renderer. Measured 2026-11-16 (temporary per-thread sampler, the worker
  identified by a sample inside the renderer's label spin, two runs on the same binary, both crashed): in the
  control that worker (the consumer thread below also calls the same spin, so which thread it was is not
  established) spent 20-40 ms user and 40-60 ms kernel per 100 ms with 35-63k
  minor faults per 100 ms (about one per 4 KiB, 140-250 MiB of first touch), most user samples in one title store
  loop writing 16-byte rows at computed offsets. A whole-process condition-wait counter in that run read near zero;
  the later per-thread measurement below contradicts it and supersedes it. The arm populated every writable direct-memory mapping at map time
  (`MADV_POPULATE_WRITE`, 7.4 GiB in 2.7 s on the mapping threads): the worker's faults fell to 0-3 per 100 ms
  and it went almost idle, but the pool still emptied (low 1.9 MiB against 12.0 MiB in the control, both read
  only while the pool had a block) and the same null write ended the run. The arm is confounded: one 3 GiB
  mapping arrived 0.1 s after the pool's first block and its populate held the guest for 1.1 s inside the
  window, so its slot-advance count (0-1 per 100 ms) is not comparable with the control's (20 advances over the
  1.4 s the pool lived). It also sped up every other writer of that memory, not only the renderer. Populating
  direct memory up front is therefore not a fix; that first-touch cost is the brake is neither shown nor
  excluded. Read offline afterwards: the main thread and a consumer
  thread hand frames over through two title counters and a condition variable. The main thread's fixed-step
  update stops producing while the producer counter is more than one ahead; the consumer waits until the
  producer is ahead, runs a frame step that advances a frame slot and spins in the same label loop on that
  slot's label, then increments its counter. The writers read so far are title code; the producer counter has
  about 27 references and none was traced to an event Kyty delivers. The main thread's hottest host address in
  the two runs sampled for it was `clock_gettime` in the vDSO, reached through the time imports
  of the title's event pump, i.e. the title's own pacing loop. Measured afterwards (four runs on
  temporary samplers, three crashed, one reached 60 fps; Kyty still at the same HEAD):
  - The consumer limits. In all four runs the producer counter stayed more than one ahead in 18-20 of 20
    samples per 100 ms through loading, so the main thread waits on the consumer, not the reverse.
  - Wall-clock samples of the consumer alone (200 Hz, 196 samples from 4.0 s to the crash at 5.0 s, the
    thread bound by its wait on the handshake condition, return addresses found by a stack scan): 43 % in
    Kyty's graphics submit waiting for the batch's decode (`GraphicsRing::Submit`, decode completion), 63 of
    those 84 samples reached from `CommandBuffer::AllocateDW` when the command buffer filled; 34 % in the
    title's wait until the queue's renderer has finished all submitted work; 21 % blocked on a futex inside
    the consumer's own copy on the CPU: libc `memmove` (instruction addresses spread across the copy loop, around
    the crash address) called from the title's upload routine at the crash's return site, with first-touch faults
    (2-30k minor faults per 100 ms on that thread). That matches its CPU counters (about 100 ms user and 80 ms
    kernel from 4.4 to 5.0 s).
  - The submit wait is the command processor's own time on those batches: per 100 ms window the submitter
    waited about 980 ms over 1.3 s. About half matches `CommandProcessor::Run` on the same batches (windows of
    173/169, 99/99, 101/101 and 97/97 ms wait/run); the other half is one 493 ms wait whose batch ran 7 ms while
    the command processor spent 470 ms after the decode in the flush span (buffer flush, API flip and the
    submission-completion wait, which runs after the decode completion is signalled and holds the thread
    before the next batch). Which of those three calls took it was not measured; the three windows before it
    show no submits and no `Run`, the same shape as the idle command processor recorded earlier in this entry.
    Suspended `WAIT_REG_MEM` waits, with a GPU or a host producer, took 0 ms, and the temporary slow-resource
    counter reported no slow creations in that window. The submit wait itself is the recorded contract ("A
    graphics submit returns after its batch is decoded").
  - Code note, not linked to this title: `MSpaceFree` (`source/lib/Core/src/MSpace.cpp`, about line 909)
    holds the process-wide mspace registry mutex across the arena free, so frees in unrelated arenas serialize
    behind it.
  Open: which call holds the 470 ms flush span, and what `Run` does inside the ~100 ms batches (the recorded
  candidate is the physical window export, 8-16 ms per 64 MiB window, measured earlier in this entry); also what
  the thread that signals the queue's completion condition does while the consumer waits on it (34 %). A
  wall-clock sample of the command-processor thread and of that signaller, with the flush span split into its
  three calls, would settle them.
  Measured next (two runs, same samplers plus the command-processor thread and the condition's signaller,
  flush span split): the 470 ms flush did not recur (buffer flush 0.1-1.2 ms per 100 ms, flip and
  submission-completion waits 0). `Run` is where the submitter waits. Inside it the command thread's wall
  samples are, in the first loading burst, about 155 ms in `FlipQueue::Wait` (an earlier flip of the same
  display buffer has not completed; that burst made 14 frames in about 200 ms against the 60 fps present limit
  these runs use, so this is flip pacing), and otherwise the physical window export (`udmabuf` creation) and
  the populated-page query (fixed above), which are kernel CPU time: 4-8 kernel ticks per 100 ms in windows
  with 54-126 ms of `Run`. Between batches it waits for the next one. The signaller is a title worker: about half of its samples are in the title store
  loop recorded above, with 9-53k minor faults per 100 ms (host first touch of direct memory) and 30-70 ms
  kernel time per 100 ms, the rest waiting. Open: the window export on the command thread and host first
  touch of direct memory; their earlier recorded remedies (huge pages, populate ahead) are excluded or
  confounded.
  - Bound on the export: its samples on the command thread came to about 120 ms of a 1.2 s loading window,
    so removing it entirely returns at most about a tenth of the consumer's time; the earlier finding that
    pool lows do not follow command-thread stalls still stands.
  - One surviving run against three crashed runs, same samplers, from the pool's first block to the crash or
    2.0 s (1.4-2.0 s): net pool inflow between 5 ms samples 1,435 MiB in 2.0 s against 1,157-1,345 MiB in
    1.4-2.0 s, the consumer advanced 20 frames against 14-19, and the free low was 2.1 MiB in the surviving run
    against 1.9-8.3 MiB in the crashed ones. Neither the inflow nor the frame rate separates the outcomes, so these samplers do not capture what decides the
    crash. Declared limit: the stop remains intermittent (about half of the runs) and unexplained; further
    runs on these samplers are not expected to settle it.
  Other stops, each in one boot:
  - `PPSA33802 - My Little Puppy`: `vkCreateGraphicsPipelines` result -13 (`GraphicsRenderPipeline.cpp:956`);
    reproduces with the old copy flow.
  - `PPSA18391 - Afterdream`: double free in the guest's exit handlers (`cxa_finalize`); reproduces with the old
    copy flow.
  - `PPSA03524 - Grand Theft Auto: San Andreas – The Definitive Edition`: unsupported writable storage-image format
    69.
  - `PPSA35399 - Castlevania: Belmont's Curse`: unsupported render-target format 0xa
    (`GraphicsRenderAttachments.cpp`).
  - `PPSA27604 - SEKTORI`: unsupported image numeric format 57 (`ShaderSpirvImage.cpp:741`).
  - `PPSA06438 - Let's Build A Zoo`: VideoOut flip with an invalid index (`VideoOut.cpp:2621`).
  - `PPSA38010 - Suika Game` and `PPSA20052 - Worms Armageddon Anniversary Edition`: unresolved imports in
    `Json2` and `NetCtl` (`RuntimeLinker.cpp:1164`).
  - `PPSA05496 - Builder's Journey`: the install has no `sce_sys` folder. The parameter-file load ignored its
    failure, so the run stopped later at the add-on step with a message about call order; the load now stops
    the run at once and names the missing file.
- **Open, found on the way.** Three other readers compare a register with `extended.start_register` without the
  user-data base: `ShaderEudDescriptorLoadIsUnmapped` (`ShaderResources.cpp`), `ShaderScalarLoadNeedsGuestAddress`
  (`Shader.cpp`) and `recompile_sload_guest` (`ShaderSpirvBuffer.cpp`). Not changed; no installed title is shown to
  reach them with a non-zero base. Direction: subtract the base as `ShaderMatchesEudPointer` does, with a test per
  reader.
- **Onset of the OCTOPATH format-load frontier event: as old as the boot that reaches it.** On
  `PPSA09809 - OCTOPATH TRAVELER II` (cold private cache, no input, Debug console filtered to the frontier line)
  the `st=2 f=11` event, with an `st=1 f=5` sibling, first appears on first-parent `main` at the 2026-10-06
  integration merge (#11), about 49 s into boot; its parent of 2026-10-01 exits with signal 11 about 2 s into
  boot, so nothing older can show it. Each later `main` merge checked with a window of at least 120 s emits it (the
  three merges after #11 at 49-50 s, the 2026-10-14 merge at 43 s), and so do the commits checked inside the
  2026-10-16 merge, at about 40 s. A first bisection with a 40 s window pointed at the guest-path cache commit of
  2026-10-15, but its parent emits the same events at about 40 s: that commit only shortened loading. Commits
  before 2026-08-04 lack the Debug frontier line. The event therefore started when the boot first reached that
  shader, not with a change to the bind check; this holds for first-parent `main` only, since the commits
  inside the #11 merge were not run. Each run with the 120 s window stopped at 59-60 s on an error that was not
  examined. The format-load fix above removes both events: none in one 40 s
  run on the fixed head, while its parent emits them at about 21 s.
- **Held.**
  - `v_alignbyte_b32`: the RDNA2 text shifts by `8 * S2[4:0]`, which runs past the 64-bit pair for values above 7.
    It is not added until a second published source settles the selector width.
  - `v_dot*` (VOP3P 0x13-0x19): whether gfx1013 has them is not established.
- **Remaining, in suggested order.** First, stops seen in strict runs, starting with the intermittent `SLoadDwordx4` refusal if it returns.
  Then undecoded forms: VOP3 24-bit `mul_hi`, `min3/max3/med3` on 16-bit integers,
  64-bit shifts and `v_mad_i64_i32`; the F64 ALU; MUBUF D16 loads and stores and the remaining atomics; MTBUF
  stores; DS `_rtn` atomics; (the F32 divide helpers and the sub-dword MUBUF and DS forms: see "Divide helpers, SAD
  and sub-dword memory forms" below);
  GLOBAL stores and atomics; MIMG `_c`, `_cl`, `_o`, `gather4`, `get_lod` and `msaa_load`; `s_getreg` and
  `s_setreg`; DPP wave shifts, `row_bcast`, `row_share` and DPP8.

## Leads from another implementation's change list (2026-11-10)

Commit `bf43d7646`, Ryzen 5 7600, Intel Arc A770, ANV Mesa 26.2.x, 60 fps limit, strict runs of 45 to 60 s from boot
without input.

- **Excluded: back-off after failed event-flag polls.** The lead: a guest that polls one flag in a loop spins a host core,
  because a failed poll costs a system call on the console and almost nothing here. A temporary counter on
  `KernelPollEventFlag` and on `KernelWaitEventFlag` with a zero timeout found no such call in
  `PPSA03355 - Hades`, `PPSA21567 - Astro Bot`, `PPSA09076 - DREDGE`, `PPSA01341 - Demon's Souls` and
  `PPSA15552 - Dead Cells`. The counter engaged: it counted 262,144 waits in DREDGE, 8,192 in Demon's Souls and 1,024 in
  Dead Cells in the same runs, all with a non-zero or absent timeout. The runs stop at boot and menus; gameplay was not
  sampled. Reopen only with a title that shows zero-timeout waits or polls at a high rate.
- **Already covered: file reads into write-tracked guest pages.** `KernelRead` and `KernelPread` take a
  `VideoFrameMemory::HostWriteLease` on the buffer, which restores write access to tracked pages before the host read.
- **Already covered: repeated upload checks of an unchanged range.** `GpuMemory::Update` reuses the stored hash when
  `ChangedSince` reports the object's dirty generation unchanged, and `Rearm` skips blocks already proven armed.
- **Not applicable as stated: branch-free bounds-checked buffer loads.** The translator's buffer access guard tests for
  a zero-record descriptor, not a per-offset bound, so there is no per-load range branch to replace.
- **Excluded: a per-invocation cache of the last guest-address entry (2026-11-19).** Keeping the last matched entry of
  the in-shader guest-address lookup in private variables regressed the BVH kernel of `PPSA21567 - Astro Bot` from
  5.77 to 10.76 ms with spills 272 to 487; details in `docs/titles/robot-platformer.md`.
- **Open, not checked:** storage views of a mip past the descriptor's last level; batching of blocking GPU readbacks and
  publication of GPU writes to pages the guest reads often; `userfaultfd` write tracking in place of `mprotect`; one
  staging copy per synchronization and release of clean, unused buffers.

## Guest primitive reset is ignored; host restart is slow on ANV (2026-11-19, open)

Worktree commit `e8433b68e` plus temporary diagnostics, Intel Arc A770 (DG2), ANV Mesa 26.2.x, 60 fps limit.

- **Defect (not fixed).** `PPSA21567 - Astro Bot` writes `GE_MULTI_PRIM_IB_RESET_EN = 0x1` (reset on, match-all-bits
  off) and never writes `VGT_MULTI_PRIM_IB_RESET_INDX` in a 175 s strict run (`rst1`). Kyty drops both registers
  (`GraphicsRunJmpTables.cpp:450` and `:910`) and builds every pipeline with `primitiveRestartEnable = VK_FALSE`
  (`GraphicsRenderPipeline.cpp:579`). The index scan of the same run found no indexed draw whose largest index is
  all-ones for its type, so ignoring the reset changed no primitive in that run. A draw that does carry an all-ones
  index with reset on is cut on the console and drawn here. What the console uses as the reset index when the guest
  never writes it is not established.
- **Host cost on ANV.** A standalone Vulkan test (no emulator; `VK_EXT_primitive_topology_list_restart` enabled,
  triangle lists, rasterization on, restart as dynamic state) shows that turning restart on lengthens the effective
  vertex-reuse window from about 16-20 vertices to more than 64. On a 128x128 grid drawn in 32-quad column strips,
  vertex invocations per primitive fall from 0.766 to 0.520. Yet the same draws run much slower: a 1024x1024 grid
  with a trivial vertex program takes 7.2-7.6 ms against 4.5 ms, and with 256 or 1,024 dependent FMAs per vertex
  7.5-7.8 against 1.2-1.4 ms and 22-24 against 3.7-4.5 ms. The RADV iGPU shows no reuse change. In the game run,
  80-frame windows with host restart on lowered invocations per primitive by 8-12 % (0.71 to 0.645 in the last
  scene), but the two such windows in the heaviest scene (about 1,170 draws) took 154 ms of render-pass time against
  36-39 ms in the windows around them. The run had left the route and its per-draw index counts were not compared
  with the bench threshold below, so those two windows are unattributed.
- **What the cost depends on.** The slowdown follows the index count of one draw, not the index values or the
  restart topology. With 256 dependent FMAs per vertex, at equal total work: up to about 0.8 M indices per draw,
  restart on is 10-18 % faster when the work is instanced (draws of 98 k indices are the exception, 17 % slower);
  at 1.6 M indices it is 1.7 times slower, and at 6.3 M 6.5 times. Repeating a mesh 16 times in one draw is 6.5
  times slower, while 16 instances of it are 8 % faster; adding 4 M to every index value changes nothing. Strips
  slow down the same way, and baked and dynamic restart behave the same. Splitting the 6.3 M-index draw into 16 to
  256 separate draws with restart on removes the slowdown but not the gain: 1.255 ms against 1.175-1.26 ms off,
  despite 10 % fewer invocations. On Gfx12.5 the driver sets `3DSTATE_VFG.ListCutIndexEnable` from the restart state
  (`update_vfg_list_cut_index`); a consistent reading, not proven, is that the global vertex fetch then stops
  splitting a draw into small batches across the geometry slices, which explains both the larger reuse window and
  the loss of parallelism inside one draw. Vulkan exposes no control over that distribution.
- **Direction.** No performance lever: restart gains only on instanced draws, not reliably, and RADV shows no reuse
  change. For correctness, mirror the guest reset only for draws whose index scan finds an all-ones index (and
  for indirect draws, whose indices are not scanned), so the common case keeps restart off on ANV.

## 3D-to-compute switches cost about 7 us each on ANV (2026-11-19)

- **Observation.** A standalone Vulkan program on the A770 (ANV, Xe KMD) recorded 60 pairs of a one-triangle
  render pass and an 8-group compute dispatch in one command buffer. Alternating them took 17.3 us per pair against
  3.0 us with the passes first and the dispatches after; with 1024x1024 targets the gap is about 13 us per pair.
  The RADV iGPU shows no gap (0.25-0.27 us per pair either way). A compute-to-compute memory barrier adds about
  3.6 us per dispatch on the A770.
- **Bearing on titles.** Kyty records guest dispatches in guest order on one queue, closing any open render pass
  first. At 60-80 alternations per frame (`PPSA21567 - Astro Bot`) the switches cost about 1 ms per frame; that
  title's skip tests of its small dispatches gave 6 ms once and nothing in another scene
  (`docs/titles/robot-platformer.md`), so the switches are not shown to be a lever there. Regrouping dispatches would need proof that no draw in between reads or
  writes what they touch.

## Unit test that depends on test order (2026-11-19, open)

`EmulatorGraphicsState.GpuMemoryRetiresLinkedReadOnlyBuffers`
(`source/unit_test/src/emulator/UnitTestEmulatorGraphicsState.cpp:3118`) fails under
`kyty_unit_test --gtest_filter='EmulatorGraphics*' --gtest_shuffle` with `--gtest_random_seed=22` and `33` and passes
with seed 11 and in file order. It fails the same way with the two GPU-memory overlap tests added on 2026-11-19
excluded, so another test leaves global GPU-memory state it depends on. Suggested direction: give it an address range
no other test maps, or free what it creates, as `GpuMemoryFreeDeletesExactRange` does.

`EmulatorGraphicsState.StorageTextureArrayDescriptorsAreViewsOfTheLiveArray`
(`source/unit_test/src/emulator/UnitTestEmulatorGraphicsState.cpp:6565`) has the opposite dependence (seen
2026-11-22): it fails when run alone with `--gtest_filter` and passes in the full suite, so it relies on state an
earlier test leaves. Same suggested direction: set up everything it reads itself.


## Wave32 lane-mask demand (2026-11-19, fixed on t247)

The split-wave mask plan (`ShaderLaneMaskPlanOf`, `source/emulator/src/Graphics/ShaderMaskAnalysis.cpp`) decides
which lane-mask producers may keep only their own part's bits. The decoder names a VALU lane mask as an SGPR pair
(`vcc`, `s[26:27]`) even in a wave32 program, where it writes only the low word. The plan read it as a write of both
words, so a mask the guest left in the high word looked dead behind it. In `PPSA21567 - Astro Bot` program
`0xbf8ee9fc` sets EXEC from `vcc_hi` after a `V_MAD_U64_U32` whose carry names `vcc`. The compare into `vcc_hi` was
lowered part-local, its EXECZ branch tested each part's own bits, and a part with no active lane skipped a range
holding rendezvous. The other parts then waited for it until the GPU job timed out. The fix narrows each instruction
with `ShaderWave32LaneMasks` before the plan reads it, as the scalar liveness already does
(`ShaderScalarLiveness.cpp`). It applies to every guest wave32 program that has a plan: split wave32 compute and
wave32 pixel programs. In the Astro dunes run 10 compute and 8 pixel modules changed against a t246 run; two t246
runs differ in 2-3 pixel modules, `0x6bcfb82d` in both. Regression test:
`EmulatorShaderMaskAnalysis.Wave32LowMaskWriteKeepsHighWordDemanded`.

With the plan fixed, the layout splits wave32 into 8-lane parts on a host whose subgroups go down to 8 lanes
(16 elsewhere): a 16-lane part there holds 64 dwords a lane, and a measured wave32 program spilled 1,171 times at 16
lanes against 50 at 8. On the Intel Arc A770 (ANV) with a 6 s toggle on t247, 8 against 16 lanes measured:
`PPSA21567 - Astro Bot` dunes 31.56 against 38.81 ms a frame; `PPSA07393 - Gori: Cuddly Carnage` menu 48.29
against 56.50 ms (`gori2`; four captures, two per arm, byte-identical); `PPSA17221 - Minecraft` world 30.64 against
29.74 ms (`mcall1`, within noise; no wave32 split was seen there). Under the rule with no toggle, Astro dunes
measured 30.61 ms (`w8warm3`, one run with GPU profiling on) and the Gori menu 48.19 ms with captures byte-identical
to `gori2` (`gori8`). The part width is already in the compute shader id (`Shader.cpp`), so the rule needs no
translator version bump. Against t246, before the plan fix raised the 16-lane cost, the Astro dunes gain is about
4 ms (`tog8`: 35 against 31 ms). `PPSA17221 - Minecraft` on the rule build measured 33.70 ms in the world at about 5,400
draws a frame (`mcw8`) and 26.66 ms at about 4,400 (`mcw8b`), against 29.74 ms in the 16-lane arm of `mcall1` at
about 5,400. `mcw8` ran 29.8-30.7 ms at about 5,430 draws for its first 20 s, matching `mcall1`, then slowed to
36-38 ms at the same draw count; a fixed layout rule cannot cause a change in the middle of a run. The slow windows
follow the sampled GPU clock: `mcw8` ran 1,895-1,900 MHz in its fast windows and 1,515-1,720 MHz while slow (38.4 ms
at 1,515 MHz), and the early slow windows of `mcw8b` ran 1,482-1,555 MHz against 1,847-1,932 MHz later. The process's
own share of render-engine cycles also fell in those windows (`mcw8` 66-67 % fast against 56-61 % slow; `mcall1` 44 %
in its 980 MHz window), which a GPU-bound slowdown would not do: the frame slows upstream of the GPU and the clock
follows. The cause is open; foreign GPU work in those windows was not checked.
The two rule runs
spread by 7 ms, and the in-run toggle above bounds the width's effect there to about 1 ms.

## Shader identity followed the guest's texture data (2026-11-21, fixed)

**Observed.** On the `PPSA21567 - Astro Bot` fight route, warm runs still compiled new pipelines (0.5-1.3 s
of graphics pipeline misses a run). One guest program had 96 SPIR-V modules in the private cache, another 69,
and the modules of one program differed only in constants. The translator merged two loaded T#s into one
resource whenever their descriptor words were equal (`ShaderResources.cpp`, the dynamic, split and nested
texture paths). One program reads 39 T#s from 39 distinct table words; by content it bound 10 to 23 resources
depending on which slots held the same texture in that draw, and the resource indices are part of the shader
id. The texture part of the id also held each sampled texture's exact `Format()`, so one program split again
per bound format although a sampled image is declared by its numeric class alone (the translator reads the
format of a sampled image only through `VulkanGen5ImageNumericType`; DstSel, mip range and storage view type
are read for storage images, which keep their full id fields).

**Change.**
- A loaded T# shares a resource only with one read from the same table words. Extended descriptors, static
  or loaded, name their EUD words by start register; split and nested T#s match their own table slot. Content
  equality is still required, so no merge binds different descriptors. Static EUD textures were already one
  per slot.
- A sampled Gen5 texture adds its numeric class to the id instead of its format; bit 16 keeps those values
  apart from the 16-bit formats of older keys, so existing caches stay valid without a translator version bump.

**Limits checked.** Over the 1,554 Astro Bot and Minecraft modules, slot keying gives at most 40 loaded
textures a module (64 is the capacity). A first build that keyed only on the slot of other loads hit the
capacity at 64 in the Astro world map: the dynamic loads re-read EUD words that the program also reads as
static textures, which the content merge had folded together. Keying on start register removed it.

**Verified** on Intel Arc A770 (Mesa ANV), strict 60 fps-limited runs, private caches:
- Astro Bot: after two warm-up runs, run `sl8` compiled 6 new modules (warm-up runs 142-259) and none for the
  two split programs; no graphics pipeline miss from 150 to 248 s; three cold driver compiles of 0.7-1.6 s at
  249-252 s were new content. Captures correct. Two of the warm-up runs lost the time-based route after a
  slow boot (14 s more between the resident and the first level load, both right after a full build and the
  unit tests); runs after them booted normally.
- `PPSA17221 - Minecraft`: world at 82.8 s, about 199,700 draws a second at more than 4,000 draws a frame against
  192,600 before the change (`mcck1`); the first run after the change (world at 132 s) was the cache warm-up.
- 424 shader and graphics-resource unit tests and the three CTest gates passed.

**Open.** The per-draw cost of binding duplicate slots separately was not measured on Astro Bot (its route
reached a different phase in the measured run). A third program that split on fields outside the texture
records was not rechecked (run `sl8` compiled none of its modules); pipeline misses explain a few of the deepest fight dips (2 of 40 sub-29 seconds in `hs3`, 3 of 14 in
`ck1`), not the 28-29 fps seconds where the GPU is at its limit.

## Samplers paired with views by slot number (2026-11-21, fixed)

**Observed.** On `PPSA21567 - Astro Bot` (local game patch set, dunes), characters and near terrain were washed
white by the volumetric fog. The full-screen fog apply loads the 2D scene depth with an image load (no sampler)
at texture slot 0 and samples the 3D fog volume (slot 67) with sampler 0. The volume coordinate of a pixel 1-1.5 m
from the camera lies half a slice before slice 0.

**Cause.** Sampler state that depends on the sampled view, the W address mode (CLAMP_Z only applies to 3D views)
and the ForceUnorm allowance (2D views only), paired a sampler with the read-only views whose texture slot equalled
the sampler's slot. Texture and sampler slots are separate user-data offsets, so the depth view paired with
sampler 0 and the volume did not; the sampler was created without the R coordinate and Vulkan's default repeat
replaced the guest's clamp. Linear filtering wrapped near-plane lookups into the far slice. A bounded log showed
exactly this pairing (sampler slot 0, CLAMP_Z 2, views 0/2D and 67/3D) on every bind of that draw.

**Change.** `BindSamplerViewShapes` pairs through `sampler_indices_mask`, which the resource parse builds from the
image-sample instructions and which comparison eligibility and the border-color class already use. A sampler
with no instruction pair (loaded through a descriptor table) still checks every read-only view.

**Verified** on Intel Arc A770 (Mesa ANV), 60 fps-limited runs:
- Astro Bot, patched dunes route: Astro, the robots and the sand show full contrast in every capture, matching the
  run with the fog apply skipped; before the change the same views were washed white. Patched runs are not
  strict runs.
- `PPSA17221 - Minecraft`: world at 83.8 s, death screen correct, 61 frames a second with none over 50 ms.
- 2,830 unit tests (the two sampler-pairing tests updated, one case added for an unpaired 2D load sharing the
  sampler's slot number) and the CTest gates passed.

## Fragment transport parameters overlapped the vertex push constants (2026-11-22, fixed)

**Observed.** On `PPSA21567 - Astro Bot` with the guest's non-tiled deferred-lighting renderer selected by a local
game patch, the dunes showed only ambient light: no direct sunlight and no sun shadows. The lighting draws go
through fragment transport (capture draw, scan and pack, shade compute, resolve draw). A bounded read-back of the
transport control buffer showed every band of those draws failed with zero records written, so the resolve
discarded every pixel and the lighting target kept its cleared value.

**Cause.** The capture and resolve programs read their kernel parameters (band origin, record and wave
capacities) from push-constant offset 0, and the draw pushed them at offset 0. The guest vertex program's user data
is also pushed at offset 0, and that push is recorded after the transport push, so the capture read the vertex
program's user data as its parameters, flagged the band failed and wrote nothing. No host code reads the failure
flag (`control[1]`), so the draws were dropped without a message. Every transported draw whose vertex program
pushes user data was affected, on every title.

**Change.** The capture and resolve parameter blocks are declared at the pixel stage's push-constant offset, the
slot the normal pixel path already uses after the vertex user data (`Shader.cpp`, push offset rule). The pipeline
layout's fragment range, the generated SPIR-V member offsets and both `vkCmdPushConstants` calls use that offset,
and pipeline creation fails explicitly if the block would pass `maxPushConstantsSize`.

**Capture contention (perf).** With the draws working, the capture draw took about 33 ms per band in the intro
scene (`INTEL_MEASURE`): every covered quad reserved its record with a compare-and-swap loop on one counter. Records
and waves are now reserved with one atomic add; an add that passes the capacity fails the whole band, as the loop
did, and readers bound records and waves by their capacities. Capture time fell to about 0.45 ms per band and the
frame's GPU time from about 320 to 63 ms.

**Verified** on Intel Arc A770 (Mesa ANV), 60 fps-limited runs (patched runs are not strict runs):
- Astro Bot with the deferred-lighting renderer: lit dunes, robot and sun shadows match the default renderer's
  captures, rechecked on the committed build; about 11 fps (see the title record).
- Astro Bot with GI off only (default renderer): status samples of 32-40 fps at 120-160 s, image correct.
- `PPSA17221 - Minecraft`: world at 83.8 s, death screen correct.
- 2,830 unit tests (resolve module test updated to check the placed member offsets) and the CTest gates passed.
- Not run: `PPSA03524 - Grand Theft Auto: San Andreas – The Definitive Edition`, which also uses fragment
  transport (record of 2026-11-05 above); it is not in the Linux matrix.

**Shade width (perf, 2026-11-22).** The shade stage ran every transported pixel program as a guest wave64 on two
32-lane host subgroups (`requiredSubgroupSize` 32), the layout guest compute left behind because large programs
spill at that width (8-lane rule above). The shade now takes its part width from the same register rule
(`ShaderSplitWavePartLanes` over the pixel program's VGPR count) and pins the shade pipeline to it. Astro Bot
dunes with the deferred-lighting renderer (`INTEL_MEASURE`, last 30 frames of a warm run): the shade compute went
from 57.6 to 6.8 ms per frame (8 dispatches, new driver hash), the frame's GPU time from 95.1 to 44.1 ms, and the
run from about 11 to 25-27 fps in the dunes (GPU 97-99 % busy), image correct. The capture (2.7 ms) and resolve
(1.5 ms) stages and the transport compute passes were then the larger part of the transport cost. 2,830 unit
tests (the shade module tests build at 8, 16 and 32 lanes) and the gates passed. Excluded: forcing 16-lane parts
on the hot 72-VGPR lighting program raised the shade from 6.8 to 11.6 ms per frame, so 8 lanes stays.

**Transport bands and counters (perf, 2026-11-22).** Four changes, each measured with `INTEL_MEASURE` on the
same dunes route and its capture checked:
- The scan, pack and resolve stages read the failure flags with plain loads instead of atomic reads (earlier
  passes publish them behind a barrier). Frame GPU 44.1 to 41.5 ms.
- A band that replays a single primitive is planned for its pixel area instead of twice it: one primitive
  covers each 2x2 tile at most once. The lighting draw (one full-screen primitive at 1920x1080, 10 lane words)
  went from 8 bands of 138 rows to 4 bands of 278 rows inside the same 128 MiB budget; fills 1.69 to 1.49 ms.
  The transport passes summed did not drop (11.4 to 11.8 ms, pack 0.94 to 1.05 ms), so this change is recorded
  as halving the band count, not as a measured frame gain.
- The capture reserves records with one atomic add per subgroup from a claiming lane (never a helper) instead
  of one per quad: capture 2.84 to 1.59 ms per frame.
- The capture numbers each primitive's quads with one add per subgroup and primitive instead of one per quad:
  capture 1.59 to 1.13 ms, and the shade 7.07 to 5.25 ms, because a guest wave now gathers neighbouring quads.
Clean run after all four (no driver measurement, 60 fps limit): light dunes gameplay 31-33 fps (was 28-29), the
heavier stretch at 133-142 s 26-29 fps (was about 25), the intro 25-26.5 fps (was 23-24), median 32.0 over
99 s, all GPU-bound. Still under 30: the intro and the heavier stretch. Their attribution is open: frames under
the driver measurement are longer than clean ones (38.5 ms against about 31 ms in light gameplay, 52.7 against
about 36 ms in the heavier stretch, about 600 and 1,055 events per frame). A two-point fit puts that at roughly
12-15 us per event, so per-event totals such as the 391 depth-only draws per frame may be inflated; lines with few
events rank more reliably. The fit is an estimate from two regimes, not a measured overhead.

**Open.**
- The transport failure flag is never read on the host. A band that fails for any reason drops its pixels
  silently. Suggested direction: read the flag back at retirement in a bounded diagnostic and count failed bands.
- `DepthStencilCopy.cpp` (about line 586) declares the guest vertex range at the vertex bind's push offset and the
  expand-to-color fragment parameters at offset 0. If a guest vertex stage with user data and the colour expansion
  meet in one pipeline, the same overlap occurs. Not observed; suggested direction: place the fragment block after
  the vertex range as above.

## Program-relative loads translated through a window resolved at bind (2026-11-22, measured)

**Observed.** On `PPSA21567 - Astro Bot` with the deferred-lighting renderer, the intro runs at about 25.9 fps
(median of 17 seconds, GPU-bound). Its two hottest pixel programs, `0x8e59fdb1` and `0xa9bf243a`, translate every
guest load through the device-address directory walk (table header, directory, then a binary search over the
entries). A flow-approximate slice of the 19 translation calls in `0x8e59fdb1` shows that every address is the
program base (the block written from the program counter) plus constants or one user-data word; three also add the
lane index. The calls are straight-line, not inside loops. A temporary build that ran each walk twice gave an
intro median of 23.2 fps against 25.9 (one pair, aligned on the same scene marks; the seconds after the intro
stayed within about 1 fps), so one walk set costs roughly 4.5 ms per frame there (linear estimate from one pair).
The directory itself is shallow (about 37-106 entries, largest region 9 entries); the cost is the dependent chain
of reads repeated per load.

**Excluded.** A per-invocation memo of the last translated window recovered about 1.3-2 ms per frame but added
register spills to both programs (2 and 4 spills, 129-131 live registers under the driver's statistics).

**Changed.** The host resolves, at bind and against the same table the device block publishes, the run of bytes
from the program base that the table entry holding it translates contiguously (bounded by the entry's size and
span, saturated to 32 bits). The window's device address goes into the program-base block's spare words and its
length into the device block's spare word. The translation compares the guest address against the window first and
walks only on a miss or when the access does not fit, so every translated address is the one the walk returns.

**Verified.** Unit test on the window bounds (entry edges, gaps, saturation, empty table); full unit suite 2,831
passed, 11 skipped, 0 failed; the integration shader-compute tests and the repository gates passed. Driver
statistics after the change: 0 spills, 112-124 live registers in the recompiled pixel programs. Astro Bot intro,
warm cache, no diagnostics: median about 27.4 fps against 25.9 (one run; the seconds after the intro match the
baseline), capture of the intro correct. A 170 s run on the committed binary: intro about 27.6 fps, light
gameplay 32-33 fps, captures correct (one run). The heavier stretch, which holds about 750 draws per frame for 10 s
in the baseline (26-29 fps), lasted one second in this run (691 draws per frame, 26 fps), so its change is not
measured; seconds compared by wall clock alone were different scenes there. The compute program
`0x0d49d0a9` (addresses mostly memory-chained, so outside this window) was not re-measured. `PPSA17221 - Minecraft`
(709 modules) and `PPSA04220 - JoJo's Bizarre Adventure: All-Star Battle R` (121 modules) compiled no program with
the window, so their clean runs do not exercise it.

## Dead-guard elision follows vector relative reads (2026-11-22, measured statically)

**Observed.** On `PPSA21567 - Astro Bot` with the deferred-lighting renderer, the intro's hottest pixel program
(module `0x97607c9e`, the translation of `0x8e59fdb1` after the program-base window) kept 591 EXEC-bit selects
around plain vector writes. The analysis that drops those guards when the old value is never read
(`ShaderAnalyzeDeadVgprDstGuards`) gave up on the whole program because it contains relative moves: a relative read
may load any register, so the analysis could not see which writes stay live.

**Changed.** Only scalar relative moves still disable the analysis (they may read or write any SGPR, EXEC
included). A vector relative read counts as a read of every register its lowering may load: the aligned candidates,
the one register of a proven literal M0, or the registers reachable from the bounded M0 values. When that set is
empty the analysis keeps every guard. Relative moves themselves keep their guards.

**Verified.** Focused unit test: a guarded write to a candidate register of a later relative read keeps its guard
while a write below the base loses it; ignoring relative reads makes the test fail. In the hot program the selects
fell from 591 to 319, instructions from 6,943 to 6,756 and live registers under the driver's statistics from 124 to
118; it still compiles at SIMD8 only. One Astro Bot run on the new translation (cold translation cache): intro
capture correct, about 27-28 fps, so no frame-rate change is claimed. `PPSA17221 - Minecraft` reached the world at
84 s on the new translation with a correct capture; whether any of its programs took the new path was not counted.
Unit suite 2,832 passed, 11 skipped; shader-compute integration 3 passed and 1 skipped (`PairedWave64`); the three
repository gates passed. In the SPIR-V of the two hottest intro pixel programs the EXEC-bit selects fell from 591 to 319
and from 631 to 347; each removed guard stays as a select on a constant condition, which the driver folds. A 170 s run on the same binary: light gameplay at about 550 draws per frame 32.0-32.7 fps, as in the run
before the change on the same scene; a short stretch of 530-800 draws ran 21-30 fps for five seconds. The capture
in the light dunes is correct. One capture landed in the second where the scene cuts (draws and render-engine load
fall) and is all black. Two runs on builds from 2026-11-19, before the change, show single-colour captures at the
same point of the route (frames 3,797-3,892), so the black frame predates the change.

**Excluded.**
- Wrapping each guarded run in a branch on the lane's EXEC bit instead of a select: the old value stays live across
  the branch as it does across the select, so register pressure does not drop.
- A variant keyed on the value of M0: in this program M0 is a bit field of a dword that `s_buffer_load_dwordx4`
  reads from memory, not a user-data word. A variant per value needs proof that nothing writes that dword between
  bind and draw; not pursued.
- A temporary build that forced the first M0 candidate ran the intro at 32.6-33.6 fps, but the other candidates then
  read zero and the capture differed, so it is not a price of the relative moves.
- The ceiling with both the EXEC selects and the relative-move select chains folded (6,943 to 5,080 instructions,
  SIMD16 offered, intro 31-32 fps by program replacement) needs two folds that are not sound. One compile of that
  ceiling at 79 live registers (106 at SIMD16) was offered SIMD16; a threshold near 90 is an estimate from it.
- Treating relative reads as reading no register at all (temporary build): no further guard is freed in this
  program, so the candidate registers are not what keeps the remaining 319 selects.
- Folding only the relative-move select chains to the first candidate (program replacement, not sound): instructions
  6,756 to 5,844 and 6,945 to 6,397, live registers 118 to 107 and 113 to 100, still SIMD8 only, driver cycle estimate
  down 5.5 % and 3.5 %, memory sends 134 to 131 and 147 to 145. Measured time fell more (7.85 to 5.66 and 6.55 to
  5.62 ms per frame in the intro under `INTEL_MEASURE`), but the image differed, so that drop is not a price. A sound
  lowering keeps all eight candidates live and saves less than this bound; not pursued.
- The address walks of the hottest intro program as the remaining cost: its 19 loops under the driver's statistics
  are the binary search of one translation helper, entered only when the program-base window misses. Every
  translated site is a buffer load whose address is the descriptor base plus an offset, with a second translation only
  when the load crosses a page. A temporary replacement that marked any miss in the program's colour output showed
  no marked pixel in two intro captures except one faint one-pixel row, while a control that marked every
  invocation tinted visible bands, so the output does reach the screen. Forcing every call to miss cost the intro
  about 1.5 fps (one run, about 26.5-27 against about 28.2), which is what the window saves. The walks therefore
  rarely loop in this program; its cost is the guest body.

**Miss shortcut below the directory base (2026-11-22, translator 253).** The same marker painted almost every pixel
of the second hot intro program (`0x8ae329c2`). A three-colour variant showed that the searches do not resolve: the
address is inside the buffer range of its descriptor but no table entry holds it, and it lies below the directory
base. The descriptor comes from a 64-bit pointer that the program reads from memory with a scalar buffer load, so
these are null or small pointers that read the table's zero prefix. Nine of the ten translated sites use that
descriptor. The lookup now returns the zero prefix for any address below the directory base before the region
search. No entry starts below that base, so no result changes. The intro and two gameplay captures render correctly.
Measured under `INTEL_MEASURE` in the matching intro scene (about 16 events of the program per frame), against the
ranking before the change:
- Raw: 6.68 ms against 6.31 ms. That run's whole frame was 44.6 against 38.6 ms.
- Normalized by the whole frame: about 5.8 ms, a saving of about 0.5 ms.
- Normalized by the hottest intro program (`0x247d14ca`), whose walks almost never miss: the ratio between the two
  programs went from 0.814 to 0.811, within noise.

The work removed is real; its frame-time share is too small to separate from noise in one run.

**Ranking on the translation of 2026-11-22 (one run under `INTEL_MEASURE`, per-event lines inflated).** In the
cinematic after the intro (about 600 events per frame) and in the light gameplay scene the largest item is the
fragment-transport shade kernel at about 5 ms per frame in 4 dispatches (8 lanes, 13,076 instructions, 521 sends,
94 spills and 286 fills, 185 live registers under the driver's statistics). In the heaviest stretch (about 845
events per frame) no item leads: draws without a pixel program 5.6 ms over 304 events, pixel program `0x6948ce42`
3.8 ms, shade 3.0 ms, `0x0d49d0a9` 2.4 ms over 13 dispatches (the per-draw geometry front, run as a compute pass;
see the split LDS record below). That module compiles at 8 lanes with
39,300 instructions, 1,445 sends, 674 spills, 977 fills and 267 live registers. In the intro two shade modules of the same size (two translations) cost
about 1.8 ms per frame together.

**Excluded.** Running the dead-guard analysis on programs that go through fragment transport (it is skipped for
them): the shade module dropped only from 94 to 87 spills and 286 to 250 fills, and the cinematic after the intro
rendered dark at a scene that is lit on the translation without it (same scene, about 360 draws per frame). The skip
stays; why the analysis is unsound there was not established.

## Lane reductions whose temporary is reused before the reads (2026-11-22, fixed)

**Observed.** On `PPSA21567 - Astro Bot` with the deferred-lighting renderer, the steady dunes scene ran at
26.7-27.7 fps, GPU-bound (render engine about 98 % busy). The top GPU line under the driver measurement was the
fragment-transport shade (compute `0x2ff63bc1`, about 3.5 ms per frame, plus capture and resolve). Both lighting
pixel programs of that renderer went through transport only because native admission refused them: each ends
with a whole-wave reduction (EXEC widened, permute steps, EXEC restored, lane reads), and between the EXEC restore
and the lane reads the program writes a new value into the register the permute steps used as a temporary. The
reduction matcher (`ShaderFragmentLaneReduction.cpp`) stopped at the first instruction after the restore that was
not independent of the network, so the reads after it were never matched and the partial-wave proof failed.

**Changed.** Between the restore and a read, an instruction that keeps EXEC, reads no network register and
overwrites one now removes that register from the network instead of ending the match; a read of that register
after it is no longer a network read. The dead-network check starts right after the restore, so an overwrite
before the reads leaves its register dead or residual by the same rule as any other write, and it skips the
accepted reads themselves. The proof is part of the shader identity, so no translator version change was needed.

**Verified.** Focused unit test: reads after an overwrite of the permute temporary are admitted as a partial
wave with the expected lanes, and an overwrite of a seed register before the reads is still refused. Focused
suites (native wave, lane reduction, NGG, guest address, fragment transport) 190 passed; full unit suite 2,833
passed, 11 skipped; the three repository gates passed. One Astro Bot run on
the fix (60 fps limit, the first after it, so the changed programs were translated anew): median 33.7 fps against 27.7 on the base route before it, the dunes scene at
33.6-34.7 fps, captures at 65, 120 and 140 s correct (space intro, dunes with coins, shadows, the robot). On
static regions of the dunes captures the mean colour of the far dune and the wall face is the same as before the
fix to one unit; the foreground sand and a shadow differ by 4-8 units, as much as two runs before the fix differ
from each other. One run
under the driver measurement on the same binary: no dispatch of the shade over 4,978 frames, against 9,684
dispatches from frame 1,530 on the build before. Its scenes lag the route under the measurement and its captures
show only the intro and cinematics, so the absence is shown there and not in the dunes. The only compute program
new in that run costs about 0.12 ms per frame. `PPSA17221 - Minecraft` reached the world at 79.7 s with a correct
capture, median 37.6 fps over the run (no earlier per-second samples on the same route to compare). `PPSA03524 -
Grand Theft Auto: San Andreas - The Definitive Edition` (the other title with transported draws): the first run
after the change stalled near frame 490 until about 100 s, like the earlier cold-cache run (consistent with new
translations compiling, not shown; whether its transported programs changed admission was not checked); the next run reached the street at frame 900 with a correct capture at 6-8 fps, as before.

A second run on the same binary with the translations now cached: median 33.7 fps again, 14 of 123 seconds under
30. The seconds at 45, 58-59 and 71 s of the first run (GPU 14-53 % busy, 2-22 fps) are gone, so they were
translation and pipeline compiles of the changed programs. Captures at 85, 95 and 160 s are correct.

**Still open.** The seconds still under 30 on the cached run: the dunes run with dust at 81-85 s (670 draws per
frame, 27.8-29.7 fps, GPU 91-98 % busy) and 94-96 s (810-1,170 draws, 26.7-27.6 fps, GPU 70-85 %); three intro
seconds at 29.6-29.7 (GPU 84-88 %); and host stalls at 60-62 s (12.6-15.8 fps) and 160 s (16.7 fps, GPU 47 %),
not classified. One-time stalls of 0.25-1 s at first use of new pipelines (129-132 s and 154-157 s on an earlier
cold-cache run) were not seen on the cached runs; the route is timed by wall clock and desyncs when load times
change, so the scene at 154-157 s may not have been reached.

## Own EXEC bit under WQM of a quad-gathered tested mask (2026-11-22, measured)

**Observed.** On `PPSA21567 - Astro Bot` with the deferred-lighting renderer, three hot pixel programs that run
as native lane-local waves kept most of their destination guards (`OpSelect` on the invocation's own EXEC bit):
450 of 1,111 selects in the first, 440 of 2,071 and 361 of 1,969 in the two lighting programs. The first runs
its body under `S_WQM_B64 EXEC, X` after `S_CBRANCH_SCC0` skips to the dead tail when `X` is zero. The guard
analysis saw that EXEC only as "WQM of a subset of the entry mask" and kept every guard under it; in the
lighting programs EXEC became unknown at the whole-wave reduction entry (`S_ORN2_SAVEEXEC_B64`) and was never
recovered. All three compiled at SIMD8 only.

**Changed.** Lane-local fragment programs gather every mask over the invocation's own quad
(`Spirv::GathersMasksInQuad`, shared with the mask ballot emitter). A gathered pointwise B64 mask operation
stores only its quad's bits and its SCC is `pair != 0`, read per invocation by the SCC branch. So on the nonzero
edge of `S_CBRANCH_SCC0/1` that pair has a set bit in this quad, and WQM of it sets the invocation's own EXEC bit.
The per-invocation lane-active lattice in `ShaderDeadVgprMask.cpp`, used before only for compute programs with
lane-private masks, now also runs for these programs with that rule, and with WQM of an active EXEC or of an
all-ones pair. An EXEC branch no longer implies the own bit there, since EXECZ tests the quad. The tested pair
and SCC fact is dropped by any write to the pair, by any other SCC writer, and at joins that disagree.

**Verified.** Focused unit test: the proven shape drops the guard; with the gate off, an ungathered operation,
the pair rewritten after the branch, a different WQM source, SCC rewritten before the branch, an EXECZ branch
instead, or the body on the zero edge of `S_CBRANCH_SCC1`, the guard is kept. The emitter link was read:
`SCC_NZ_2` loads the stored gathered words, and `S_WQM_B64` is computed per word from the stored pair. Focused
suites 227 passed; full unit suite 2,845 run, 2,834 passed, 11 skipped, 0 failed; the three repository gates
passed. In the translations of a fresh-cache run the own-bit selects dropped from 450 to 35-36 (the first
program's variants), 440 to 273 and 361 to 195; the removed guards stay as selects on a constant. The first
program and its variants now also compile at SIMD16 (2,682 -> 2,205 instructions, SIMD8 cycles 16,958 ->
15,649 by the driver's statistics); the lighting programs stay SIMD8 (4,024 -> 4,015 instructions). 179 of
470 translated modules changed in that run. Captures of the intro, cinematics and the dunes (shadows, dust,
coins, the robot) are correct. Two cached runs on the base route: median 35.6 fps (13 of 116 seconds under 30;
a route variant whose heavy scene at about 740 draws per frame held 32.6-36.6 fps) and 33.7 fps (14 of 124,
the same route as the record before). The dunes run with dust is unchanged: 81-86 s at 655-693 draws per frame
25.6-29.7 fps (was 27.8-29.7) and 94-95 s at about 1,000 draws 21.7-27.7 (was 26.7-27.6), so no frame-rate gain
is claimed. The stall seconds at 77-78, 94-95 and 111-112 s each coincide with new SPIR-V modules written in
that second (the route reaches new variants on each run), so they are first-use translations. `PPSA17221 -
Minecraft` reached the world at 77.7 s with a correct capture, on a warm cache that may not hold the new
translations.

**Caveat.** Neither this change nor the lane-reduction record before it raised the translator version, so a
cache written by an earlier build kept its old modules under the same keys. The "was" figures above come from
runs on such a cache (written before the lane-reduction change), so they are not a clean baseline for either
change. The version is now 254; existing caches are rebuilt on first use.

**Still open.** The dunes run with dust (81-86 s and 94-95 s) stays under 30 (ranked in the split LDS record
below); the lighting programs still keep 273 and 195 own-bit selects; first-use translation stalls remain on every new route
variant.

## Split-wave LDS order between fields of one lane slot (2026-11-22, measured)

**Observed.** On `PPSA21567 - Astro Bot` with the deferred-lighting renderer, the dunes run with dust (81-86 s,
655-693 draws per frame, 25.6-29.7 fps) is GPU-bound (render engine busy 87-98 %). A driver-timed run at draw granularity over
frames 3,500-4,050 (30.5 ms per frame measured) puts the per-draw geometry front first: 11.5 ms per frame over 353
dispatches (86 each of 64, 192, 3,200 and 4,032 threads at 25-31 us, almost flat in size, plus 3 large), then a
clear at 1.9 ms and two computes at 1.8 and 1.5 ms. That 11.5 ms is a serialized upper bound (see the batch
measurement below). This is the program earlier records call `0x0d49d0a9`; the
driver hash follows the translated module, so it reads `0xdef7a99c` on translator 254 and `0x15c1621e` on 255.
Its module (39,300 instructions, 674 spills, 8 lanes) held 79 control barriers: the guest's 5 `S_BARRIER` and 74
split-wave rendezvous. 55 of the rendezvous sat between consecutive writes of five runs of 12 `DS_WRITE_B128`, each run
storing one record per lane at offsets 128-304 from an address `v_mul_u32_u24` by 768 or 192 computed in the same
block. The order analysis knew no address there (the multiply has no program-wide value), so every write in a
run was ordered against the one before it.

**Changed.** `ShaderSplitLdsOrder.cpp` now also reads, for an access without a known range, the multiply that
set its address in the same straight-line block under the same EXEC (`v_mul_u32_u24` or `v_lshlrev_b32` by a
constant). The product is a multiple of the factor in every lane when the factor is at most 256, since a 24-bit
operand cannot then wrap 32 bits; a larger factor keeps only its power of two (768 -> 256). Two accesses whose
addresses are multiples of a common slot, whose fields are disjoint and fit in that slot, cannot touch the same
bytes from different lanes, so no rendezvous is placed between them. Translator version 255. A second change
fixes a defect found in the same analysis: an LDS access inside the entry block that comes before the address
register's last entry-block write used that final value as its own; it now uses the value its own block proves
(version 256).

**Verified.** Focused unit tests: disjoint fields of one slot need no order; the same field, fields wider than
the slot, the address rewritten or EXEC set after the multiply, and a factor of 384 with fields 132 bytes apart
are ordered; an entry-block access before the address's last write is ordered. Full unit suite 2,848 run,
2,837 passed, 11 skipped; the three repository gates passed. In the translated modules the geometry front drops
from 79 to 24 control barriers (the 55 in-run rendezvous); three other modules, not identified, drop from 60 to
34. On this title every module of translator 256 matches one of 255 by barrier, word, instruction and multiply
counts. Driver timing of the front on 255 was taken on a different scene than the dust ranking (the route took
the variant without the dust stretch): the 3,200- and 4,032-thread dispatches measure the same in both runs
(31.4 and 31.7-32.0 us), while the smaller sizes move both ways with the scene mix, so no per-dispatch gain is
claimed. A strict run on 256 that took the dust variant (not warm: it wrote 83 new cache files, at 76, 89, 94-95,
98-100, 113-114 and 124 s): 80-85 s at 620-677 draws per frame, with no module written, held 28.9-29.7 fps with
the render engine busy 89-98 %; the dips at 94-95 s (busy 74-81 %), 99-100 s (68-94 %) and 113-114 s (11.9 fps,
busy 34 %) coincide with new modules, so they are first-use translations; median 33.7; one run, no frame-rate
claim. Captures on 255 and 256 of the travel tunnel, the space map, the
cinematics, the crash landing, the dunes with dust and the wall with coins are correct; the dark frames at about
84-95 s of the other route variant also appear in an earlier run of that variant built before this change. The
crash-landing scene (about 740-770 draws per frame) held 32.6-35.7 fps on 255 with the render engine busy
91-98 %, as in that earlier run; on 256, in the run right after one that stopped at the save menu, it held
23.8-30.7 fps with the engine busy only 74-89 %, so those seconds waited on the host, not on the unchanged
modules; that variant was not re-run warm. `PPSA17221 - Minecraft` reached the world at 82.2 s on a cold cache
with a correct capture. `PPSA03524 - Grand Theft Auto: San Andreas – The Definitive Edition`: the street at
frames 700 and 900 is correct, with no dot grid, on the second run (the first, cold, reached only the intro
text).

**Measured without per-dispatch flushes.** At draw granularity the driver measurement flushes at every event,
so the front's back-to-back dispatches, which its segment records with no barrier between them, run one after
another. A run at batch granularity times each command-buffer chunk instead; a front segment's dispatch count
reads from its chunk size (404 + 156 bytes per dispatch). Against the translator-255 draw-granularity run, same
module and same segment shapes: one-dispatch segments measure the same (288 vs 290 us, 268 vs 265 us), segments
of 2 to 32 dispatches take 0.04-0.65 of their serialized sum (most 0.18-0.52: 1,088 -> 383 us for 8, 380 -> 74
for 12, 1,550 -> 280 for 16, 537 -> 192 for 18). A second batch-granularity run took the route variant with the
travel tunnel (captures at frames 4,166 and 4,756). Frames carrying the 258-dispatch segment, which the dust frames of the
draw-granularity run also carry (scene not captured; about 39 fps), spend 2.5 ms per frame in the front, the 258-dispatch segment 1.6 ms of it, and 17.9 ms of GPU work in 24-26 ms of wall time. The travel tunnel,
a 30 fps stretch, measured 29.6 ms of GPU work per frame with 2.7 ms in the front; against those frames the added
time sits in the render-pass chunks (the chunk that opens with the pulled draws 2.3 -> 9.1 ms, the chunks that
open with a color clear 0.75 -> 5.4 ms). The dust frames themselves were not reached by a batch-granularity run:
under the driver measurement the route takes the other variant.

**Excluded.** The geometry front as the main cost of the sub-30 stretches: its segments overlap, 2.5-2.7 ms
per frame in the frames measured without per-dispatch flushes. Split rendezvous as that cost, for the same
reason. Compute ranked from draw-granularity driver timing: it serializes back-to-back dispatches.

**Still open.** A batch- or render-target-granularity ranking of the dust frames themselves (the measured runs
take the other route variant), and which draws inside the render-pass chunks of the travel tunnel take its added
11-12 ms. In the dust seconds of the clean run the command processor waits on fences for about 100 ms per second,
so those seconds are not command-processor-bound. The stretches stay at or under 30.

## Uniform branch around the swizzled buffer address (2026-11-26, excluded)

`PPSA21567 - Astro Bot`, patch mod 0, Intel Arc A770 on Mesa ANV. The raw buffer address helper computes both the
linear and the swizzled address on every buffer access and selects one afterwards. The swizzle enable bit and the
stride come from the buffer descriptor, which is scalar, so a branch on them is uniform. Translator 257 branched
around the swizzled arithmetic; the generated modules passed `spirv-val` (542 of 542) and the full unit suite.

The driver's static report for the dust particle simulation went from 19,074 to 20,622 instructions, from 61:101
to 51:77 spills and fills, and its cycle estimate from 1.93 M to 2.12 M; a second spilling dust program went from
379:647 to 301:474 and 2.83 M to 2.77 M cycles. Driver timing at draw granularity, against a translator-254 run:
the simulation took 319 us per dispatch at 25,408 elements against 309 us, and 493 us at about 52,000 against
484 us at about 59,000. A compute program of 8,388,608 elements whose module is the same on both translators
measured 1,523 against 1,522 us, so the GPU clock matched. Three warm strict runs on 257 ended with exit 0: one
took the travel tunnel, two reached the dunes while still writing first-use modules (104 and 66), and the dust
start held 28.7-29.7 fps at 640-700 draws per frame with the render engine busy 96-98 %, against 28.9-29.7 at
620-677 on translator 256.

**Excluded.** Branching around the swizzled arithmetic: the simulation is 3 % slower at equal element counts and
slower per element above that. The selected form stays.

**Measured.** The dust frames ranked at draw granularity on 257 (574 frames, 34.8 ms of serialized event time per
frame): two pixel programs drawn with the same vertex program take 13.5 ms, one of them 7.1 ms in 5.6 draws
(about 1.26 ms per draw) and the other 6.5 ms in 22.9 draws; compute takes 3.3 ms in 62 dispatches of one program,
and the single 8,388,608-element dispatch above 1.7 ms.

**Still open.** Why those two pixel programs cost what they do on this driver (dispatch width, spills, samples
per pixel), and a ranking of the dust frames without per-event flushes.

## Program-relative scalar tables read through the program window (2026-11-26, measured)

`PPSA21567 - Astro Bot`, same setup as the record above (Intel Arc A770 on Mesa ANV, 60 fps present limit).

**Observed.** In the dust particle pixel programs (guest checksums `0xc4a8f3bb` and `0x55db270b`), 18 of the 19
guest address translations belong to 9 `s_buffer_load_dwordx4` whose descriptor is built by `s_getpc_b64`,
`s_add_u32`/`s_addc_u32` with a constant and `s_mov_b32` of a record count of 64: one 64-byte constant table
inside the program, after `s_endpgm`. The second translation of each load is its page-crossing half. These are
the loads the 2026-11-22 program-base window covers, so the 2026-11-19 lookup prices predate that window and no
longer describe the current translation. The driver's fragment-shader reports, matched to modules by hash (Mesa's
`src_hash` is word 1 of the BLAKE3 of the SPIR-V, little-endian; the `INTEL_MEASURE` shader identifier is word 0),
show the four particle pixel programs compiled SIMD8 only, with 0 spills and 6.6-6.9 k instructions; the nine
spilling SIMD8 pixel programs of the title do not run in the dust. Per frame the dust issues about 26 compute fills
of uniform buffers (about 1.1 MB each), 26 write-mask fills, about 13 small GDS fills and 4 geometry-segment zero
fills. The flip wait on present is about 54 us, so the present path does not explain the frame time.

**Changed.** The translator proves, by walking the unique predecessors of the load, that the descriptor is built
on every path by that idiom with literal constants. `s_getpc_b64` returns the address of the next instruction, so
the table starts `pc + 4 + K` bytes past the program base, low two bits cleared as scalar memory addresses it. Such
a load lies at a constant offset from the program base, and when it fits inside the program-base window it now
loads the device bytes directly: one bound check, a 64-bit add, and 16-byte vector loads when the device address is
aligned. Words past the record count still read 0. Loads outside the window, or at a misaligned device address,
keep the table path. Translator version 258; 257 belongs to the excluded experiment above, and its caches must not
be reused.

**Verified.** Unit tests: the idiom produces the window load and valid SPIR-V, and a redefined base register keeps
only the table path; full suite 2,850 run, 2,839 passed, 11 skipped; repository gates passed. A diagnostic run
(`s258`) printed 63 translated loads on 6 program bases, all four words wide at offsets 4,896-5,664, multiples of
16. The windows bound for those bases were 5.5-8.4 MB, so every load fits. The direct arm also needs a 16-byte
aligned device address; it was not counted at run time, but each load's scalar offset is an `s_mul_i32` by 16 in
the guest code, and a window entry over guest physical memory keeps the guest page offset in its device address,
so with a 256-byte aligned program base the arm is taken. The driver's static statistics compile both arms and grow (7,200 against 6,670 instructions
for the particle program), so they cannot measure this change. Clean binary, warm cache, quiet host (`s258d`): the
dust start held 28.7-30.7 fps at 620-880 draws a frame with the render engine 92-96 % busy, but a later stretch of
the same run held 25.7-29.7 fps at 655-749 draws, against 28.7-29.7 fps at 620-710 draws and 96-98 % on translators
256 and 257 (one run each), so no fps change is established. Two runs with a CUDA workload on the host
(`s258b`, `s258c`) fell to 21-25 fps with the render engine 67-88 % busy and are not comparable. Captures at 110
and 130 s correct. `PPSA17221 - Minecraft` reached its world on a warm second run with a correct capture; no
Minecraft program uses the program base (2026-11-22 record), so the path is not exercised there.

**Measured per draw.** Two driver-timing runs at draw granularity, translator 256 against 258, with the GPU clock
matched (the unchanged 8,388,608-element compute dispatch: median 1,522.9 against 1,520.4 us). The two heaviest
particle draws got cheaper: the `0x55db270b` module at 7,200 vertices fell from a median 2,333 to 2,008 us per draw
(mean 1,698 to 1,512 us, about 2,000-3,000 draws each), and its second module at 14,400 vertices from 1,625 to
1,369 us (mean 1,202 to 1,020 us). The main `0xc4a8f3bb` translation fell 11-13 % at matched vertex counts (24,576:
74.1 to 64.7 us; 1,536: 33.2 to 28.8 us). Smaller draws are mixed and some medians rose (the second `0x55db270b`
module at 3,840 vertices: 14.8 to 37.4 us, means 326 and 399 us; the second `0xc4a8f3bb` translation at 14,400:
45.0 to 82.5 us). Draw mode slows the route, so the two runs reached the scene at different times and equal vertex
counts do not guarantee equal screen coverage; the per-draw figures are leads, not a measured gain.

**Not pursued.** Moving the candidate registers of the runtime-M0 relative reads into one function-local array
indexed by M0: the driver's compiler source (read from a mirror of unknown version) lowers indirect access to local
arrays of up to 16 elements into if-else trees, sends larger ones to scratch memory and does not handle indirect
access to local registers, so the array can only match the select chain or lose to it.

**Still open.** The 51 runtime-M0 relative reads in `0xc4a8f3bb`, still lowered as select chains, and a ranking of
the dust cloud frames on translator 258.

**Strict boot check (2026-11-26).** The translator 258 build reached `interactive` in a strict `games-matrix` run
(startup 60 s, present 120 s, total 180 s, stability 25 s) on all eight titles of the playable set:
`PPSA21567 - ASTRO BOT`, `PPSA17221 - Minecraft`, `PPSA03969 - F.I.S.T.: Forged In Shadow Torch`,
`PPSA09076 - DREDGE`, `PPSA21402 - Balatro`, `PPSA15552 - Dead Cells`, `PPSA06084 - Superliminal` and
`PPSA28311 - Absolum`. This is a boot check; `playable-regression` was not run.

## Dust compute programs spill and walk the address table at every scalar load (2026-11-26, measured)

`PPSA21567 - ASTRO BOT`, dunes dust view, translator 258, Intel Arc A770 on Mesa ANV.

**Where compute time goes.** A draw-mode `INTEL_MEASURE` run (events serialized, so every figure is an upper
bound and small events carry a fixed floor) gave 85 dust frames at 600-950 draws: 52.2 ms per frame, of which
compute is 15.3 ms. Compute programs by time per frame (driver shader id, the BLAKE3 word 0 of the SPIR-V):

| Program | ms/frame | Worst frame | Native code (SIMD, instructions, loops, spills:fills) |
| --- | --- | --- | --- |
| `0x15c1621e` (guest `360038d0_f4cfb9a5`) | 3.47 | 12.0 ms | SIMD8, 39,705, 146, 624:816 |
| `0xe8e7b548` | 2.24 | 5.6 ms | SIMD16, 2,967, -, 0:0 |
| `0x0d882c1c` (guest `360043b0_8e51dd94`) | 1.14 | 2.9 ms | SIMD8, 41,491, 146, 630:694 |
| `0x393dd516` | 0.99 | 30.8 ms | SIMD8, 16,733, -, 379:647 |
| `0x0cb0deab` | 0.86 | 1.8 ms | SIMD16, 3,466, -, 60:89 |
| `0x81541bdd` | 0.79 | 2.2 ms | SIMD16, 7,476, -, 67:250 |
| `0x736d54a9` | 0.50 | 1.4 ms | SIMD8, 19,074, -, 61:101 |
| `0x156d2129` | 0.39 | 1.4 ms | SIMD16, 4,135, -, 30:118 |

The native statistics come from a run with `INTEL_DEBUG=cs,vs,fs`, the driver's shader cache disabled and an empty
pipeline cache (a filled pipeline cache loads binaries and prints no compiles). The driver's `src_hash` is BLAKE3
word 1 of the same SPIR-V. The dust frames' vertex programs and their heaviest pixel programs do not spill.

**The loops are the guest-address lookup.** In `0x15c1621e` the translator calls its guest-address lookup at 145
sites, one per translated scalar load plus a second one where a load crosses a page. The driver inlines every call,
which gives the 146 loops. 69 of the calls use one base: a pointer that the program loads from memory (an SGPR pair
plus 80 bytes) and then reads at many offsets. The lookup's directory step, entry search and entry checks are
dependent loads. Offline, the same module with the lookup body replaced by a plain return (unsound, statistics
only) compiles to 22,980 instructions, 767 sends instead of 1,344, one loop and 561:764 spills:fills. The spills
come mostly from the rest of the program. The driver's cycle estimate falls from 830k to 247k, but that estimate
assumes loop trip counts and is not time. In the 2026-11-19 pixel program record the table's search loop ran 0-1
times, and remembering one entry recovered only 30 % of the lookup's cost.

**Not yet priced.** How much of the time of `0x15c1621e`, `0x0d882c1c` and `0x393dd516` the lookups take. A sound
causal price is a module that walks twice and uses one result, measured per dispatch, before a translator change.
Also open: whether the pointer behind the 69 shared calls could be resolved when the dispatch is recorded.

**The worst dust frames are particle pixel work, not compute.** Same run, the 85 frames ranked by serialized time:
median 45.6 ms, worst quartile 85.6 ms against 44.6 ms for the middle quartile. The two translations of the particle
pixel program `0x55db270b` (driver ids `0x135359b4` and `0xb979c2ac`) add 9.7 and 8.1 ms per frame to the worst
quartile. The next differences are `0x15c1621e` (+4.0 ms) and four programs of 2.2-3.0 ms each. The 30.8 ms of
`0x393dd516` is one dispatch, in three consecutive frames (30.8, 11.5 and 11.0 ms) and in none of the other 82,
where its median is 0.35 ms per frame. It is a one-off and not the source of the dips. In the SPIR-V of the first
translation, 444 of its 1,624 selects form 57 chains of 7-8 candidates on one M0 variable (M0 = 0, 5, ..., 35), and
484 more have constant conditions, which the driver folds. The same chain shape in the hottest intro pixel program
was priced on 2026-11-22 (above), and its cheap lowerings were excluded there.

## Acm FFT and convolution reverb (2026-11-28, implemented, run pending)

- **Trigger:** `PPSA38500 - Grand Theft Auto VI` stopped on the unbound `sceAcm_FFT` while loading. Its audio engine
  imports `sceAcmContextCreate`, `sceAcmContextDestroy`, `sceAcm_FFT`, `sceAcm_ConvReverb_SharedInput`,
  `sceAcmBatchStartBuffers` and `sceAcmBatchWait`. The firmware dump has no Acm module with code, and the SDK `.prx`
  is a stub, so the contract comes from the published header and sample code only.
- **How the title uses it:** a loader copies time-domain IR samples to scratch and transforms up to ten blocks per
  batch with `sceAcm_FFT(2·B, count, fp32, inputs, IR format, outputs, ZERO_2ND_HALF)` into its own IR block store.
  Per audio frame it records `ConvReverb_SharedInput` with one input, one IR, gain 1.0 and `iBlockCount` 1, starts
  the batch, and polls `sceAcmBatchWait` with timeout 0. This is the sample code's pattern; the title was not seen
  reading the spectra itself.
- **Change:** the six entries are bound (`LibAcm.cpp`); the transforms live in `AudioAcm.cpp`.
  - The job builders validate their arguments (sizes 512/1024/2048, block sizes 256/512/1024, formats, 128-byte
    alignment, 1:N, N:1 and N:N channel layouts, `iBlockCount` 1) and append Kyty's own command words to the batch
    buffer, never more than the published size macro, or return `BATCHBUFFER_FULL`.
  - `sceAcmBatchStartBuffers` runs the batch on the calling thread, so the first wait returns 0 and releases it.
  - Published facts used: the batch info and reverb structure layouts, the error codes, byte offsets in the batch
    info, the packed spectrum (DC and Nyquist in the first complex value), `ZERO_2ND_HALF`, and that a block
    transform is `B` samples followed by `B` zeros.
- **Inferred, not published:** forward transform unscaled and inverse scaled by `1/N` (the sample's FFT, multiply,
  IFFT path pins only the round trip), the `e^-j` sign, IEEE binary16 for fp16, the history update at record time
  with the position naming the newest block, overlap-add through `pTemps` with no added latency, `Out.pPcm`
  overwritten, and `INVALID_BATCH` for a batch already released. While a title builds its IR blocks with
  `sceAcm_FFT`, the scale and sign stay internal; a title that loads pre-transformed IR blocks would see them.
- **Stops the run (not modeled):** split FFT flags, truncated IR blocks (`pSizes`), the inline statistics job, a
  non-null batch error report. IFFT, Panner, Notification, `SharedIr` and the `_2` variants stay unbound.
- **Tests:** `FftPacksDcAndNyquistIntoTheFirstBinAndZeroPadsOnRequest` and
  `ConvReverbReproducesTheImpulseResponseAcrossBlocks` (fp32 and fp16 IR and history) drive the bound exports.

## Waterfall moves narrowed by the values of their lane index (2026-11-28, fixed)

- **Trigger:** `PPSA38500 - Grand Theft Auto VI` compiled one compute pipeline from boot without finishing it; from
  about 70 s the command processor waited on it and the title's own watchdog later wrote to address 0. The module
  was 3.0 MB of SPIR-V (35.8k `OpSelect`): sixteen guest waterfall loops of the shader were not lowered, so each
  `v_movreld`/`v_movrels` became a select or store over about 180 candidate VGPRs.
- **Why they were not lowered:** the guest schedules `s_andn2_b64 rest, rest, exec` between its relative writes, and
  the matcher required the moves to be contiguous; it also treated any relative write as able to overwrite the
  index register.
- **Change (`ShaderWaterfall.cpp`, translator 263):**
  - The matcher accepts one `s_andn2` among the moves and asks whether a move can reach the index register from
    the index's values on loop entry.
  - A forward scan from the last enabled label collects the values a VGPR can hold: literals, `v_bfe_u32` with a
    literal width, `v_and` with a literal mask below 32, and `v_lshlrev`/`v_lshrrev`/`v_mul_u32_u24`/`v_mul_lo_u32`
    of known sets, at most 32 values. Each value is tied to the EXEC it was written under: copies keep the EXEC
    version, `s_and`/`s_andn2`/`v_cmpx`/`s_and_saveexec` narrow it, any other write starts a new one, and a value
    holds only where the current EXEC descends from its version (both mask words). Relative writes kill the
    registers they can reach, and calls reset the scan.
  - `ShaderLaneValuesOnEntry` exposes the set to the SPIR-V emitter, which lowers a move over only the registers
    `base + value` reaches, falling back to the alignment rule when the set is unknown.
- **Verification:** all sixteen loops lower; on the title, agent snapshots at 50 to 75 s show no precompile
  running and no command-processor wait on one. Tests: `LowersStoresAroundTheRestUpdateWhenTheIndexValuesMissTheIndex`,
  `RefusesStoresAfterOneWhoseIndexValuesReachTheIndex`,
  `LaneIndexValuesHoldOnlyWhereTheirDefinitionRanAndNoRelativeWriteReaches`. Other titles not yet re-run.

## Resource level counts past the 1x1 level; Standard256B storage chains (2026-11-28, fixed)

- **Level count:** a T#'s `max_mip` is the resource's level count minus one (ISA image resource table), and a
  title declared 12 levels for a 512x512 32_32_32_32_UINT Standard4KB texture. The standard (4 KiB, 64 KiB) and
  Standard256B mip layouts refused counts above log2 of the larger side plus one; they now accept up to the
  field's 16 levels, each level one element at least. A sampled host image still ends at its own 1x1 level
  (Vulkan's limit, the rule storage chains already used), so the extra guest levels have no host storage. Test:
  `BlockViewOfCompressedChainSharesTheChainLayout` (a 16-byte block view and the BC7 chain it covers share every
  level's offsets, tail placement and sizes).
- **Standard256B storage chains:** a storage descriptor of a tile-1 chain bound at a second base level became a
  second object over the same range, and object creation stopped. Standard256B joins the tilings whose storage
  chains keep one host mip per level (`StorageTextureUsesMipBacking`); its level-0 upload is the tile-5 one. The
  existing test of that rule now lists tile 1.

## Storage-texture equality test depends on test order (2026-11-28, open)

- **Defect:** `EmulatorGraphicsState.StorageTextureArrayDescriptorsAreViewsOfTheLiveArray`
  (`source/unit_test/src/emulator/UnitTestEmulatorGraphicsState.cpp:6587`) fails when run alone and
  passes inside the full suite (316/316). `StorageTextureObject::Equal` reads the global Gen5 flag
  (`GuestIsGen5`), and only earlier tests in the suite call `Config::SetNextGen(true)`.
- **Direction:** set the guest generation inside the test, as the neighbouring Gen5 tests do.

## Divide helpers, SAD and sub-dword memory forms (2026-11-29, implemented, translator 305)

Decoded and lowered without a title that needs them: `v_div_scale_f32`, `v_div_fmas_f32`, `v_div_fixup_f32`,
`v_sad_u8`, `v_sad_hi_u8`, `v_sad_u16`, `v_msad_u8`, `ds_read_i8/u8/i16/u16`, `ds_write_b8/b16`,
`buffer_load_sbyte/sshort` and `buffer_store_byte/short`. The tests in
`source/unit_test/src/emulator/UnitTestEmulatorShaderNarrowOps.cpp` check decoding, lowering and SPIR-V validation.
They check no values. None of these ran on the GPU in a title.

- **Divide helpers.** The RDNA2 text contradicts itself in three places. Each fix is inferred, not checked on hardware.
  An exact float32 model of the compiled divide sequence (two pre-scales, the reciprocal, five FMAs, `div_fmas`,
  `div_fixup`) was compared with correctly rounded division. It gives the exact result on 25 cases, one for each
  pre-scale branch plus 0/0, inf/inf, x/0, x/inf and NaN. It also gives the exact result on 39958 of 40000 random
  operand pairs, with and without a reciprocal 1 ulp off.
  - `div_fmas`: the text scales by 2^32. The pre-scale moves one operand by 2^64 in either direction, so the result
    is scaled by 2^64 when the scaled quotient (S2) is at least 1.0 and by 2^-64 otherwise. A fixed 2^32 is wrong in
    both scaled cases.
  - `div_scale`: when 1/S1 and S2/S1 are both denormal, the text scales the denominator by 2^64. That overflows,
    since |S1| > 2^126, so it is scaled by 2^-64.
  - `div_fixup`: the overflow test reads `exponent(S1) == 255`, which the infinity and NaN cases before it make
    unreachable. It is applied to S0 instead. Quotients of 2^192 or more otherwise end as NaN (inf - inf in the
    refinement).
  - **Known limit:** the 42 remaining pairs are denormal quotients one unit off. Fma followed by Ldexp rounds twice,
    where the hardware rounds once. Clamp and output modifiers on the three helpers are refused.
- **DS sub-dword writes** merge through a compare-exchange loop. A separate atomic clear and set would leave the OR of
  two lanes that write the same byte, a value neither lane stored. `ds_write_b8` therefore leaves the decoder's
  refused list (`UnitTestEmulatorShaderLdsBounds.cpp`).
- **Defect, found and not fixed:** `FormatWriter::StoreWords`
  (`source/emulator/src/Graphics/ShaderSpirvBufferFormat.cpp:631`) merges a partial dword with OpAtomicAnd and then
  OpAtomicOr. It is used by format stores narrower than a dword, and now by `buffer_store_byte/short`. Two lanes of
  one dispatch that store different values to the same byte leave their OR. Direction: the compare-exchange merge
  used for DS sub-dword writes.


## Vector-memory and LDS loads wrote inactive lanes (2026-11-29, fixed, translator 314)

- **Trigger:** `PPSA38500 - Grand Theft Auto VI` hung the GPU in a 64-lane compute program that runs a decoupled
  look-back scan. Each group takes a ticket with a buffer atomic, publishes its aggregate in a 20-byte entry (four
  payload dwords, then a status dword), and lane `l` reads entry `ticket - 64 + l` until no status is zero. Lanes whose
  entry index is negative leave the read under EXEC and keep their earlier value, 1. In the decoded device hang
  (`xe` devcoredump, the walker before the active head), the program spun in that loop.
- **Cause:** RDNA2 applies EXEC to vector-memory and LDS instructions ("Vector memory instructions ... are also
  subject to the EXEC mask"). Kyty's stores and atomics already gated on EXEC, but every buffer, typed, global and
  `ds_read*` load wrote its destination VGPRs in all lanes. The masked-off lanes loaded zero over the value they had
  to keep, so the wait never ended.
- **Change (`ShaderSpirvBuffer.cpp`, `GuardVectorLoadDestinations`):** a vector-memory or DS load reads its
  destination VGPRs first, and after the load writes each register back as the loaded value where EXEC is set and
  the earlier value elsewhere. The generator applies it after the image destination guard and before the EXEC
  token is resolved to the lane's bit (`ResolveMaskAccesses`).
- **Verification:** on the title, the scan program then completed dispatches of 10 to 168 groups with no device hang,
  and the run reached the next missing emitter (a store through a runtime buffer descriptor). Unit suite: 2915 ran,
  2904 passed, 11 skipped.
- **Not reviewed:** DS atomics with a return value and the lane-exchange ops (`ds_swizzle`, `ds_permute`) follow
  their own emitters and were not checked against EXEC.

## Assembled buffer descriptors took their count from the parameter table (2026-11-29, fixed, translator 315)

- **Trigger:** on `PPSA38500 - Grand Theft Auto VI` a compute program stored through `s[4:7]`, a buffer descriptor it
  builds in SGPRs before the store. The base and stride words come from user data, but the record count is an
  `s_mov_b32` copy of an `s_load_dword` read through a user-data pointer at a constant offset. The assembled
  descriptor collector accepted only user words and constants, so the store had no binding and the translator
  stopped with "shader emitter missing".
- **Change (`ShaderResources.cpp`, `ShaderUserTableLoadWord`):** a descriptor word may also be the dword an S_LOAD
  reads through a user-data pointer at a constant offset, read from guest memory when the draw binds, or an
  `s_mov_b32` copy of such a load whose source has one reaching write. Test
  `EmulatorShaderResourcePointers.ComposedVsharpTakesItsCountFromTheUserTable`.
- **Verification:** the title ran past that program for 170 s with no translator stop. Unit suite: 2916 ran, 2905
  passed, 11 skipped.
- **Open, not fixed:** a descriptor with a zero record count and a mapped base reaches the bind's exit "storage buffer
  range is not materialized" (`GraphicsRenderBind.cpp`, the declared-size check near line 3390), because the mapped
  prefix of a zero-byte range is zero. The defect predates this change. Direction: bind the empty carrier when the
  descriptor's range check already covers every access (robust buffer access is enabled).

## Gen5 typed buffer loads decode every buffer format (2026-11-29, fixed, translator 316)

- **Trigger:** `PPSA38500 - Grand Theft Auto VI` stopped at 130 s with "unsupported mtbuf format/component tuple:
  dfmt = 8, nfmt = 3, opcode = 0x03": `tbuffer_load_format_xyzw` of format 56, `8_8_8_8_UNORM`. The MTBUF parser and
  emitters accepted only 32-bit float formats at least as wide as the load.
- **Contract:** an MTBUF instruction takes its data format from the instruction and uses identity DST_SEL: X000,
  XY00, XYZ0 or XYZW by the format's component count (RDNA2 ISA 8.1.4, table 31).
- **Change:** the Gen5 parser accepts every value of the buffer format table (`ShaderParseMTBUF.cpp`). Loads that the
  raw float emitters do not serve go through `emit_tbuffer_format_load` (`ShaderSpirvBuffer.cpp`), which reuses the
  BUFFER_LOAD_FORMAT decoders (bound and guest-address) with the instruction's format and the identity select in
  place of the V#'s. The raw float path is unchanged.
- **Tests:** `EmulatorShaderLdsBounds.NativeMtbufPreservesHintsAndRejectsTfeAndD16Aliases` now also lowers the title's
  instruction word and X of `8_8_8_8_UNORM` and XY of `32_FLOAT` through the decoder;
  `MtbufRejectsEveryUnimplementedOpcodeAndFormatComponentAlias` now expects Gen5 to reject only INVALID and values
  outside the format table, since a load wider than its format is defined by table 31. Unit suite: 2916 ran,
  2905 passed, 11 skipped.

## Crossing branches out of nested arms reconverge through join skips (2026-11-29, fixed, translators 331 and 332)

- **Trigger:** on `PPSA38500 - Grand Theft Auto VI` compute `0x37fff068` failed pipeline creation (-13). Its two
  early-exit ladders have arm-exit branches that jump past the end of the rung they sit in to a shared head, and from
  the last rung past that head. The join-skip lowering recognized only a branch leaving a diamond's arm, so these
  branches opened selections whose merges lay outside their enclosing constructs.
- **Change (`ShaderSpirvScJoin.cpp`, `FindJoinSkip`, `CollectJoinSkips`; `ShaderSpirvWriteLabel.cpp`):** a forward
  conditional is a join skip when its target lies past the end of the innermost forward region (a forward
  conditional or `s_branch` that is not a loop or program exit) around it. The branch's arm reconverges at that end
  and a flag skips the head up to the target. The arm and the head must be entered only from within, the arm must
  not branch to the join itself, and the three points sit in the same loops. Edges must close with the constructs
  they leave (checked to a fixed point, since dropping a skip turns its branch into a structured edge): onto the
  target, only edges from before the branch, skips in the head, and skips in the arm that share its join; past the
  target, only loop or program exits, and from the head, skips whose join is this target (translator 332; 331
  checked only the entries). At one address the arms
  close innermost first, then the head guards. The rule also covers a short-circuit (`s_cbranch` to T, then
  `s_cbranch` past T). Tests `EarlyExitLadderOverSharedHeadIsStructured`,
  `ShortCircuitBranchPastAnEnclosingSkipIsStructured`, `JoinSkipRefusesAnArmExitPastItsTarget`;
  `ConditionalSkippingDiamondJoinHeadIsStructured` still holds.
- **Verification:** unit suite passed (2913 before the last two tests). On the title, the program builds and
  dispatches, and `spirv-val` over the run's 611 cached modules finds no structured-control-flow error (the
  translator 330 cache had two, both this program). Other titles: not yet re-run on this rule.
- **Open, not fixed:** the structured-control-flow acceptance check (`ShaderBuildControlFlowGraph`,
  `ShaderSpirvGenerator.cpp` near line 553) accepted this program, so an unstructurable emission reached the driver
  as invalid SPIR-V instead of a named refusal. Direction: check the emitted constructs' nesting (or validate the
  module) before pipeline creation and refuse by name.

## Bound buffer accesses follow OOB_SELECT (2026-11-29, changed, present at translator 330)

- **Contract:** RDNA2 ISA table 35: word 3 bits 29:28 of a V# select the range test. 0 and 3 test the index against
  NUM_RECORDS and the offset against the stride, 1 the index only, 2 the byte range. An out-of-range read returns
  zero and an out-of-range write is dropped.
- **Change (`ShaderSpirvBuffer.cpp`, the range guard of `emit_buffer_address_setup`):** bound-slot accesses read the
  select from the slot's word 3 and apply that test. Slots keep the guest's NUM_RECORDS and word 3; only the address
  is rewritten.
- **Verification:** `PPSA38500 - Grand Theft Auto VI` compute `0x168e0fa1` still hangs the GPU with the guard, so
  out-of-bounds bound accesses are excluded as that hang's cause (three runs).
- **Open, not fixed:**
  - Loads by guest device address (`emit_guest_buffer_access_begin`, `ShaderSpirvBuffer.cpp:931`) test index <
    NUM_RECORDS for structured and offset + size <= NUM_RECORDS for raw access, whatever the select. That matches
    select 1 and the raw case only. Direction: share the guard's select decode.
  - `BUFFER_LOAD_FORMAT` and `TBUFFER` loads set up their address with `BufferAddressRangeCheck::None`
    (`ShaderSpirvBuffer.cpp:2202`, `2264`). Direction: apply the same guard.
  - By-address rows (`WriteStorageAddressRow`, `GraphicsRenderBind.cpp:3201`) store the backed byte count in word 2,
    where the guard reads NUM_RECORDS. No observed program reaches both. Direction: keep the guest's word 2 and carry
    the backed size elsewhere.
  - `OpImageSampleImplicitLod` is emitted in compute programs that declare no derivative group
    (`ShaderSpirvImage.cpp:464`, `490`, `580`; observed in compute `0xb6e41de7` and `0xce862cc5` of the same title).
    SPIR-V requires a derivative execution mode for implicit-LOD sampling outside fragment shaders. Direction: sample
    with an explicit LOD 0 in compute unless the program declares a derivative group. `spirv-val` over the
    title's module cache reports six such modules.
  - One fragment module of the title's cache, on the fragment transport path (its entry point lists the transport,
    control, record and reference buffers), declares nine inputs at locations 0 to 8 and a two-component input at
    location 0 (`spirv-val`: conflicting input location assignment at location 0). The two-component input matches
    the custom barycentric declaration (`ShaderSpirvInterpolation.cpp`), whose location comes from the custom layout
    (`ShaderPixelInterpolator.cpp:227`, after `location_count`). Which numbering is wrong is not established.
    Direction: find the pixel program, compare the layout's `location_count` with the transport's input
    declarations (`FragmentTransportCapture.cpp:220` reads the same barycentric locations).

## Storage upload of the 64 KiB depth tiling for every element size (2026-11-29, fixed)

- **Trigger:** `PPSA38500 - Grand Theft Auto VI` stopped with "unsupported storage texture tile: tile=24 format=7".
- **Change (`StorageTexture.cpp`):** a storage image in tile 24 detiles with the depth equation of its format's
  element size (1, 2 or 4 bytes, `ShaderGen5TextureBytesPerElement`); the 4-byte-only helper is removed.
- **Verification:** three later runs of the title no longer report it.

## Compute waves that end before a barrier stay empty and leave loops without barriers (2026-11-30, fixed, translator 338)

- **Rule:** a guest `s_barrier` waits only for the waves still running; a host `OpControlBarrier` waits for every
  invocation of the workgroup. A compute wave that takes a program exit edge ahead of a barrier (or any exit edge of
  a split wave64 part) therefore stays alive with EXEC empty: the edge stores `wave_ended` and every later EXEC
  write keeps EXEC empty for that wave (`ShaderSpirvComputeWave.cpp`, `ExitEdgeKeepsWaveAtBarriers`).
- **Trigger for the rule:** on `PPSA38500 - Grand Theft Auto VI` compute `0x9e9be295` (256x2x1, one barrier, no
  loops) returned on EXEC == 0 before its barrier. The xe devcoredump on the Arc A770 showed the kernel reaching
  end of thread ahead of that barrier, and the render engine hung.
- **Defect in the rule, now fixed:** the ended wave went on through the rest of the program, loops included. A loop
  whose exit waits on values the masked vector work no longer produces never ends. On `PPSA21567 - ASTRO BOT` the
  device was lost in the first minute: the devcoredump stopped behind a `COMPUTE_WALKER` whose kernel holds the
  constant `0x39808081` (1/4080), present only in the title's four large BVH traversal programs (256 invocations,
  workgroup memory, 7 or 8 loops, none with a barrier inside). Same build: guest walk planning off still lost the
  device, and so did a warm rerun of the same cache; with the keep rule disabled the run held 60 s (1010 presents).
- **Change (`EndedWaveLeavesLoop`, `LoopHeaderBranch`; `ShaderSpirvWriteLabel.cpp`, `ShaderSpirvControlFlow.cpp`):**
  at the header of a loop whose guest range holds no `s_barrier`, an ended wave branches to the loop's merge; a loop
  that holds a barrier keeps running, so the wave still meets every barrier the workgroup runs there. An ended wave
  returns at the merge of a loop that has no exit. Programs without a keep edge emit the same SPIR-V as before.
  Test `EndedWaveLeavesOnlyLoopsWithoutBarriers`.
- **Verification:** unit suite 2927 passed. `PPSA21567 - ASTRO BOT`, 60 s bounded runs on fresh caches: no device
  loss, 930 presents at 50 s on the first build and 1073 on the committed one (intro rendering).
- **Excluded for `PPSA38500 - Grand Theft Auto VI` compute `0x168e0fa1`:** its SPIR-V is byte-identical on
  translators 334 and 338 (it has no keep edge), and a run on 338 still lost the device about 6 s after
  translating it.
- **Open:** an ended wave still runs a loop that holds a barrier with EXEC empty; a barrier loop whose exit
  depends on masked vector values would still spin.

## Storage-buffer sub-offsets apply only to V#s rewritten to a bound slot (2026-12-04, fixed, translator 342)

- Regression from 9168b5f4f (2026-12-01): `BUFFER_RAW_ADDRESS` added V# word 1
  bits [15:0] of every V# as a sub-offset. The host writes those bits only
  into the V#s it rewrites to a bound slot (word 0 then holds a slot index
  below the bound storage-buffer count). A live V# keeps the guest base there,
  and a by-address row the device address.
- Effect on `PPSA17221 - Minecraft`: a black frame crossed by a diagonal line
  (shifted vertex streams), and intermittent exits after the deferred alias
  conflict check did not stabilize.
- Fix (f8e4756ce): `emit_buffer_address_setup` (`ShaderSpirvBuffer.cpp`)
  adds the sub-offset only when word 0 is below the bound count, and never for
  reads by device address. The scalar buffer-load paths, which already assume
  a slot, are unchanged.
- Verified: a cold-cache Minecraft run reached the Ready to Play screen and
  opened the world without an exit; `kyty_unit_test` 2928 passed, 11 skipped.

## Compute dispatches are no longer split and drained (2026-12-04, removed)

- The command processor had submitted after every 8 dispatches or 256 thread
  groups and waited for the GPU after 512 groups or any indirect dispatch.
  On a compute-heavy frame this raised submissions from 24 to 83 and fence
  waits from 2 to 66 per frame, serializing the command processor behind the
  GPU. Submitting a dispatch alone does not shorten one that never finishes.
- f61f85bb7 removed the split and the drain; recorded dispatches again wait
  for the next submission the guest or the idle GPU triggers.

## Bindless heap analyses are memoized per program (2026-12-04, changed)

- `ShaderCollectBindlessHeapResources` (`ShaderResources.cpp`) ran per draw
  and repeated, for each image instruction, the storage T# flow analysis, the
  reaching descriptor-load search and a control-flow graph build. On
  `PPSA21567 - ASTRO BOT` 01.018 this was 43 % of the command-processor
  thread at the title screen (Arc A770, 20 s profile from 35 s, cold cache).
- The program's resource memo now keeps the T# origins per binding layout
  (`ShaderAnalyzeImageStorageOrigins`, keyed like the copy-read layout), the
  reaching loads per operand and the graph. Usage selection, heap
  resolution, heap matching and the consumer cap stay per draw.
- Same 30-60 s window with the profiler attached: presents rose from about 15
  to 34 per second. Without the profiler the title and the save-card menu
  hold 41-42 fps (1201 presents in 29 s, 1243 in 30 s), against 21 fps at the
  title in the 2026-11-30 reference run.
