# Kyty Bring-Up Manual (extended)

This is the extended strict-frontier manual: investigation loop, phase gates,
frontier history, and the auxiliary-agent handoff template. Consult it when
advancing the strict PS5 compatibility frontier. Day-to-day rules and
invariants live in the repository root `AGENTS.md`, which takes precedence for
process weight (do not apply this full loop to ordinary code tasks).

Note: frontier facts below are a snapshot — always re-capture the first strict
fail on the current HEAD before acting on them.

## Where records live

Per-title fixes, evidence, exclusions and open items live in `docs/titles/`;
cross-title records live in `docs/bringup/`. Each record keeps its original
heading, so a reference to a section by name resolves through this index.
Record a new finding in the file of the title that exposed it; a finding that
spans titles goes in `docs/bringup/cross-title.md`.

- [Role-playing title](titles/role-playing.md)
  - Role-playing title: blue traveler map from geometry-pass constants (2026-10-22)
  - Role-playing title: GPU hang in the story prologue (2026-10-21, open)
  - Role-playing title: story starts, cube depth samples and recycled ranges (2026-10-21)
  - Role-playing title: lost depth clears, display-buffer samples and stale covers (2026-10-21)
  - Role-playing title: Standard256B UI images ignore the descriptor pitch (2026-10-20)
  - Role-playing title: render-target storage aliases and a clean movement run (2026-10-20)
  - Role-playing title: 3D storage growth and the remaining UI defects (2026-10-20)
  - Role-playing title: storage, DCC and UI format gaps (2026-10-20)
  - Role-playing title: per-frame fills refused by partial buffer views (2026-10-20)
  - Role-playing title: the grading volume lost its blue axis (2026-10-20)
  - Role-playing title: merged geometry stage fills the grading volume (2026-10-20)
  - Role-playing title: story exposure and colour grading (2026-10-20)
  - Role-playing title: world vertex inputs read the wrong data (2026-10-20)
  - Role-playing title: the environment cube read its cleared storage alias (2026-10-20)
  - Role-playing title: mipmapped storage arrays and cube chains (2026-10-19)
  - Role-playing title: selection screen, story entry and stop fixes (2026-10-19/20)
  - Role-playing title: story start, three stops removed (2026-10-17)
  - Role-playing title: wave64 resolve pass under paired transport (2026-10-17)
  - Role-playing title menu defect (2026-10-08, deferred; not gameplay)
  - UE4 JRPG startup frontier (2026-10-07, not gameplay)
- [Robot platformer](titles/robot-platformer.md)
  - Robot platformer: the ghost in the wall shadow came from sampled cube face ids (2026-12-05, fixed)
  - Robot platformer: crash-site white blotches and the ghost in the wall shadow (2026-12-05, ghost fixed, blotches open)
  - Robot platformer: the world map lost the device when a per-cell list head grid missed its compute clear (2026-12-04, fixed)
  - Robot platformer: 8-lane wave32 split parts hold the dunes landing view at 29.8-30.6 ms a frame against 38.8 ms with 16-lane parts; the second rock stays at about 36 ms (2026-11-19, measured)
  - Robot platformer: BVH fetch merge and loop-enclosing selection cut drop 0x3666fa39 from 16.4 to 6.0 ms and lift the dunes cliff to 31.9-33.6 fps (2026-11-18, fixed)
  - Robot platformer: dunes baseline re-measured with the 2026-11-14 probe, GPU-bound with the lighting program on both builds, no GPU regression seen at about 350 draws (one base block per arm) (2026-11-18, measured)
  - Robot platformer: progress writes to save-data memory were dropped (2026-11-16, fixed)
  - Robot platformer: the studio intro video was black, a UNORM target sampled as sRGB (2026-11-16, fixed)
  - Robot platformer: freezes from the pipeline cache and array uploads, the SPIR-V working set, file status calls excluded, and texture-creation drops (2026-11-15, fixed in part)
  - Robot platformer: unpatched frame rate by scene, the transient command-bound dip, and a replay-worker poll A/B (2026-11-15, measured)
  - Robot platformer: at 960x540 the draw ring's cycle is the frame; the scheduler holds 0.2 ms of it (2026-11-14, measured)
  - Robot platformer: a 1920x1080 output with a 1280x720 internal resolution removes under a third of the GPU work and still misses 30 fps (2026-11-14, measured)
  - Robot platformer: the loop-boundary range split fails the cross-recipe sweep and stays a probe result (2026-11-14, offline)
  - Robot platformer: splitting register ranges at the light loop recovers 5.9 ms of GPU time (2026-11-14, probe only)
  - Robot platformer: the trace region costs GPU time by being compiled in, not by running (2026-11-14, measured)
  - Robot platformer: removing the trace region removes most of the lighting program's GPU time (2026-11-14, measured)
  - Robot platformer: the GPU limits the frame with the lighting program, command processing without it (2026-11-14, causal test)
  - Robot platformer: without the heavy lighting program the close-up scene holds 25 fps (2026-11-14, measured)
  - Robot platformer: not running the programs that contain intersection instructions (2026-11-12, rejected)
  - Robot platformer: the reported output size does not move the title's render targets (2026-11-12, excluded)
  - Robot platformer: GPU clock marks and the title's dynamic resolution (2026-11-12, open, frame-rate effect not established)
  - Robot platformer: render-target scaling to 960x540 under user play, and a depth-array exit (2026-11-12, open)
  - Robot platformer: BVH kernel register pressure, guest against host (2026-11-12, open)
  - Robot platformer: banded frame in the intro cinematic (2026-11-10, open)
  - Robot platformer: the guest does not pace the still dune view (2026-11-10)
  - Robot platformer: the still dune view waited on a full submission ring (2026-11-10, fixed)
  - Robot platformer: geometry output fills ran a driver divisor search (2026-11-10, fixed)
  - Robot platformer: BVH kernel spills are the guest's live ranges, no translation lever (2026-11-10)
  - Robot platformer: the command processor is worth at most 3 fps in the dunes (2026-11-10)
  - Robot platformer: geometry passes batched into compute segments (2026-11-09)
  - Robot platformer: geometry passes are latency-bound and overlap (2026-11-09)
  - Robot platformer: a dunes route, and where the dunes frame goes (2026-11-09)
  - Robot platformer: per-frame CPU read of indirect-draw records (2026-11-09)
  - Robot platformer: paired kernel measurement, arena refusal fixed (2026-11-09)
  - Robot platformer: fewer split-wave rendezvous, two refusals fixed (2026-11-09)
  - Robot platformer: remembered address-table entries excluded (2026-11-09)
  - Robot platformer: BVH intersection runs only the node's layout (2026-11-09)
  - Robot platformer: relaxed split-wave exchange spins excluded (2026-11-09)
  - Robot platformer: split-wave lane reads and compares share exchanges (2026-11-09, frame effect not isolated)
  - Robot platformer: real gameplay frame rate, internal resolution and FSR 3.1 (2026-11-02)
  - Robot platformer: green blocks in the crowd scene were MIMG D16 stores read as 32-bit (2026-10-31, fixed)
  - Robot platformer: where the render thread blocks, GPU-paced list start excluded (2026-10-31)
  - Robot platformer: hub-start guest assert, frame timeline (2026-10-30)
  - Robot platformer: PrimitiveId in the interpolation geometry stage limited geometry distribution (2026-10-30)
  - Robot platformer: heavy character draws are real content, and same-queue guest-address waits (2026-10-30)
  - Robot platformer: EXEC guard folding in lane-local pixel programs excluded at runtime (2026-10-30)
  - Robot platformer: constant loads as uniform buffers excluded, and a guest fault at hub start (2026-10-30)
  - Robot platformer: merged loads in the heavy vertex program excluded, and the BVH node fetch (2026-10-30)
  - Robot platformer: shape, inputs and split exchanges of the BVH kernel (2026-10-30)
  - Robot platformer: dune GPU cost by stage, translated program size, and concurrent sharing excluded (2026-10-30)
  - Robot platformer: stale modules in the shared shader store, and the BVH kernel cost (2026-10-29)
  - Robot platformer: GPU job timeout before the dunes, and dune wait sites (2026-10-29, localized to one dispatch 2026-10-30, open)
  - Robot platformer: Gen5 AGC HLE run reaches the tutorial level load (2026-10-26)
  - Robot platformer: fragment wave transport executes (2026-10-24)
  - Robot platformer: gameplay level stops at the fragment transport gate (2026-10-24)
  - Robot platformer: transition crash was a non-indexed transport draw (2026-10-24, fixed)
  - Robot platformer: 64-bit DS write2 and read2 stores (2026-10-24)
  - Robot platformer: mixed-view storage alias blocks the tutorial (2026-10-24, open)
  - Robot platformer: composite raw path admits a linear multi-level destination (2026-10-25, fixed)
  - Robot platformer: load-window cost per draw stage (2026-10-24)
  - Robot platformer: dune compute cost and split-wave rendezvous (2026-10-28)
  - Robot platformer: host memory, descriptor churn and a recycled view at hub load (2026-10-28)
  - Robot platformer: dune waits on aliased storage, DMA stores, pipeline churn and indirect arguments (2026-10-28)
  - Robot platformer: hub ground samples mips below the T# MIN_LOD (2026-10-28, fixed)
  - Robot platformer: hub vertex streams re-uploaded every frame (2026-10-28, fixed)
  - Native half conversion (2026-10-31)
  - Game patch trial and geometry cost (2026-11-01)
  - Label waits over aliased storage in the hub (2026-11-01)
  - Vertex program cost: EXEC and relative moves (2026-11-01)
  - Whole-wave masks in hot pixel programs (2026-10-31)
  - PPSA21567 - Astro Bot: space scene mosaic and bands (2026-10-31)
  - Robot platformer: packed half arithmetic in a hub compute program (2026-10-27)
  - Robot platformer: hub OR reductions run natively (2026-10-27)
  - Robot platformer: crash-site hub stops and intro cost (2026-10-27)
  - Robot platformer: title ship and robots absent (2026-10-27, expected without a save)
  - Robot platformer: logo particles through a split geometry pass (2026-10-22)
  - Robot platformer: paired compute compile cost (2026-10-21, closed 2026-10-22)
  - Robot platformer: worldmap stall and dark top-left quadrant (2026-10-17)
  - Robot platformer: intro frame cost on Intel (2026-10-18)
  - Robot platformer: title screen save cards (2026-10-14, fixed 2026-10-27)
  - Robot platformer: vertex attribute format words (2026-10-14)
  - Robot platformer: exposure fill and DCC metadata clears (2026-10-14)
  - Robot platformer: Gen5 dispatch TUNNEL_ENABLE (2026-10-13)
  - Robot platformer: 64-entry shader texture table (2026-10-13)
  - Robot platformer: storage image over a sampled and a buffer view (2026-10-13)
  - Robot platformer: pixel GDS append under the launch EXEC (2026-10-13)
  - Robot platformer: image atomic swap with a GLC return (2026-10-13)
  - Robot platformer: Wave32 whole-wave OR reductions (2026-10-13)
  - Robot platformer: wave32 lane masks are one dword (2026-10-13)
  - Robot platformer: SDWA low destination selects (2026-10-13)
  - Robot platformer: raw texels between aliased depth and colour views (2026-10-13)
  - Robot platformer: whole-wave OR reductions as partial waves (2026-10-13)
  - Robot platformer: worldmap admission chain (2026-10-13)
  - Reference workload runs d58-d96: stable 266 s, no fatal, still black (2026-10-04)
- [Insect platformer pair](titles/insect-platformers.md)
  - Platformer pair: intro cinematics were black (2026-10-17)
  - Platformer pair: remaining device-address waits and boot time (2026-10-17)
  - Platformer pair: unreadable glyphs were dropped command-buffer packets (2026-10-17)
  - Platformer pair: open defects seen after the glyph fix (2026-10-17)
  - Platformer pair: index range over a depth target (2026-10-16)
  - Insect sequel: intermittent depth/index overlap (2026-10-16, open)
- [Sandbox title](titles/sandbox.md)
  - Sandbox title: GPU hang at world entry again (2026-11-15, open, intermittent)
  - Sandbox title: release census and draw-front coverage under the serial submit (2026-11-12, measured)
  - Sandbox title: boot pauses with no GPU work before the main menu (2026-11-11, open, intermittent)
  - Sandbox title: vertex-front buffers read by device address (2026-11-11, built, command-processor time only)
  - Sandbox title: storage buffers read by device address (2026-11-11, built, command-processor time only)
  - Sandbox title: vertex streams fetched from the imported guest pages (2026-11-11, built, frame time unchanged)
  - Sandbox title: frame load and command-processor ceiling in the world (2026-11-10, measured)
  - Sandbox title: letters missing from the death message (2026-11-10, fixed 2026-11-14)
  - Sandbox title: snapshot comparisons in the world (2026-10-24, improved)
  - Sandbox title: GPU hang on the first world frame (2026-10-23, fixed)
  - Sandbox title: shadow cascades bound as slice ranges (2026-10-23, fixed)
  - Sandbox title: drifting dark patch on terrain (2026-10-16, open)
  - Sandbox title: missing terrain in the world (2026-10-15, fixed 2026-10-16)
- [Survival title](titles/survival.md)
  - Survival title: boot stop on a native display with a depth-only pass (2026-10-27, fixed)
  - Survival title: hosting an offline world (2026-10-15, open)
- [Fishing title](titles/fishing.md)
  - Fishing title: a write-back requested with an incomplete use stopped the run (2026-11-11, fixed)
  - Fishing title: per-draw command-processor costs at the dock (2026-11-07, partly fixed)
  - Fishing title: gray rectangles behind the first dialogue portrait (2026-10-23, checked)
  - Fishing title: command-processor CPU costs (2026-10-14, partly fixed)
- [Racing title](titles/racing.md)
  - Racing title on AMD: corruption from a degraded GPU, not from code (2026-10-17)
  - Racing title race-window correction (2026-10-11)
- [Card title](titles/card-title.md)
  - Card title: streamed music and an offline service retry (2026-10-16)
- [Preschool Unity title](titles/preschool-unity.md)
  - Preschool Unity title: unreadable EUD snapshot (2026-10-21, fixed 2026-10-25)
  - Preschool Unity title: sky-blue speckles on every outline (2026-10-19)
- [Pixel cave platformer](titles/pixel-cave-platformer.md)
  - Pixel cave platformer: compute fill cost on Intel (2026-10-19)
- [Fruit-merge puzzle](titles/fruit-merge-puzzle.md)
  - Fruit-merge puzzle: frozen on the countdown overlay (2026-11-16, fixed)
- [Puppy afterlife adventure](titles/puppy-afterlife-adventure.md)
  - Puppy afterlife adventure: washed-out image and pipeline crash (2026-11-16, fixed)
- [PPSA38500 - Grand Theft Auto VI](titles/open-world-crime.md)
  - PPSA38500 - Grand Theft Auto VI: strict boot walls (2026-11-27, open, not gameplay)
- [Puzzle title](titles/puzzle-title.md)
  - Puzzle title on AMD: two causes of the gfx ring timeout (2026-10-17)
- [Anime fighter](titles/anime-fighter.md)
  - Anime fighter: Vulkan validation errors (2026-10-23, fixed)
  - Anime fighter: excluded, one submission order across queues (2026-10-23)
  - Anime fighter: black boxes behind glyphs were a capture artifact (2026-10-23)
  - Anime fighter: excluded, submit without waiting for decode (2026-10-23)
  - Anime fighter: write-back restores protection once per run (2026-10-23)
  - Anime fighter: async round-trip latency (2026-10-23)
  - Anime fighter: write-back copies only GPU-flagged pages (2026-10-22)
  - Anime fighter: storage write-back on the label path (2026-10-17)
- [First-person puzzle title](titles/first-person-puzzle.md)
  - First-person puzzle title: scalar-join sources per label (2026-10-22)
  - First-person puzzle title: cold shader compiles, not a GPU stall (2026-10-17)
- [Beat 'em up](titles/beat-em-up.md)
  - Beat 'em up: the vertex container search walked every block of each stream (2026-11-10, fixed)
  - Beat 'em up: every draw scanned and copied a whole shared vertex pool (2026-10-31, fixed)
  - Beat 'em up: black frames in logos, cinematic and loading screens (2026-10-27, fixed)
  - Beat 'em up: device-address write-back waits (2026-10-14, open, measured)
- [Mechanical-fist platformer](titles/mechanical-fist-platformer.md)
  - Mechanical-fist platformer: stall at frame 665 with a cold shader cache (2026-11-11, open)
  - Mechanical-fist platformer startup frontier (2026-10-08, not gameplay)
- [Roguelike platformer](titles/roguelike-platformer.md)
  - A roguelike reaches gameplay (2026-10-07)
- [2D Unity action title](titles/2d-unity-action.md)
  - 2D Unity action title: native plugin waits through `_umtx_op` (2026-10-22)
- [Gothic action platformer](titles/gothic-action-platformer.md)
  - Gothic action platformer: the new-game video presents black (2026-11-16, open)
  - Gothic action platformer: read-only storage bound in place, storage 4.1 -> 1.4 us per draw; descriptor sets cached on second request (finalization -1 us per draw, net per draw unestablished); draw front next (2026-11-17, open)
- [Twin-stick shooter](titles/twin-stick-shooter.md)
  - Twin-stick shooter: first strict runs reach the menu, play is not reached (2026-11-17, open)
- [Cross-title records (2026-10-10 onward)](bringup/cross-title.md)
  - Sampled cube face ids are slice * 8 + face (2026-12-05, fixed)
  - Shader instruction coverage against the RDNA2 ISA, the vertex-front, format-load and extended lane-spill storage frontiers (2026-11-15, fixed in part)
  - Frame generation from the presented image (2026-11-15, not buildable)
  - NGG front proofs repeated for rebuilt vertex programs (2026-11-15, fixed)
  - Staging of large image fills reused after completion (2026-11-15, fixed)
  - End-of-pipe clock marks of one submission share one value (2026-11-12, defect, fixed 2026-11-14)
  - Guest rewrites of what a batch read, one and two submits later, and the one-batch-ahead estimate (2026-11-12, measured)
  - Performance plan, stage 0: release census and draw-front coverage (2026-11-12, measured)
  - Draw plan, binding layer: reuse per shader pair when every descriptor word repeats (2026-11-12, measured, not a lever)
  - Draw plan, render-target layer: repeat rate and ceiling (2026-11-12, measured, not built)
  - Shader ids of prepared draws built on the draw front (2026-11-12, built)
  - Per-draw input infos no longer zeroed through a default std::optional (2026-11-12, built)
  - Index min/max scan with AVX2 (2026-11-12, built)
  - Pending compute-fill scan stops once every pending fill was seen (2026-11-12, built)
  - Device wait-idle races a queue submit under the validation layer (2026-11-11, fixed)
  - Vertex streams from guest pages: engagement by title and GPU (2026-11-11, built)
  - Replacing a registered range leaves its chunks' buffers alive (2026-11-11, open, found by reading)
  - Depth-copy pipelines destroyed at eviction while recorded (2026-11-11, open)
  - Buffer copies with awkward sizes cost host time in the Intel driver, intermittently (2026-11-11, open)
  - Guest memory copies took a global lock to notify the tracker (2026-11-11, fixed)
  - A write-back on a shared page reads as a guest change (2026-11-10, fixed)
  - Superseded overlay snapshots held the snapshot staging (2026-11-10, fixed)
  - Populated-page query walked the backing past its range (2026-11-10, fixed)
  - Which titles record geometry passes (2026-11-10)
  - Command-processor submission ring at 32 slots (2026-11-10)
  - Buffer fills with awkward sizes cost host time in the Intel driver (2026-11-10, fixed)
  - Command-processor counters are summed thread time (2026-11-10)
  - Geometry segments on other titles (2026-11-09)
  - Large wave32 compute in `PPSA07393 - Gori: Cuddly Carnage`: split, per-lane exchange fix, min and max (2026-11-02)
  - Render engine hang evidence for `PPSA03969 - F.I.S.T.: Forged In Shadow Torch` (2026-11-01)
  - Static TLS offsets follow the module alignment (2026-11-01)
  - Pipeline cache: working set, lookup and persistence (2026-11-01)
  - Guest small-block free lists corrupted by partial-line device writes (2026-11-01, fixed 2026-11-02)
  - Storage scans and image fills in `PPSA28311 - Absolum` (2026-11-01)
  - Render target aliased by a storage view of another format (2026-11-01)
  - [Per-draw plan design](bringup/cp-draw-plan.md): stage 3a lookup-miss memo, texture binding 19-23 -> 14 us/draw (2026-10-28); stage 2 first slice excluded, 14.5% hits (2026-10-29)
  - [CP and GPU sync chain](bringup/cp-gpu-sync-chain.md): dune fence-wait links and device-side design (2026-10-29, design); link 2 reopened on an idle dune view, probe arms and `Reset` drain defect, then deferred (block form, output bound) with the geometry output cap defect, then built as a device converter and block-reading pass variant (2026-11-10)
  - Reimplemented feature leads: landed, refused and excluded; GLOBAL load alignment and EXEC defects open (2026-10-29)
  - [Tessellation design](bringup/tessellation-design.md): hull/domain mapping to Vulkan, staged plan, PATCH draws refused first (2026-10-29, design)
  - [GPU-indexed descriptor tables](bringup/bindless-tables-design.md): table-selected T#/S# and ray-tracing dispatch needs (2026-10-29, design)
  - [Performance architecture plan](bringup/performance-architecture-plan.md): release without a full drain, submit overlap, staged recording, binding floor, internal resolution and a ray-tracing option; stage 0 measured, skip of ray-traced programs rejected, one batch in flight with an own-producer rule passes three boots, release without a drain in design (2026-11-12, plan)
  - [Parallel draw recording](bringup/parallel-recording-design.md): two-stage split, 22-26 draws per pass, ceiling 9-11 fps in the world scene, not built (2026-11-10, design); one batch of submit overlap did not shrink the gap, cause open (2026-11-11)
    - First stage built: indexed-draw shader inputs prepared ahead, 10.54 -> 8.31 us per draw (2026-11-12)
    - Admitting more packets to the replay excluded: 86.5 % of draws already taken, at most ~2 ms per frame (2026-11-12)
  - [Binding over a versioned snapshot](bringup/binding-snapshot-design.md): epochs, by-address storage, texture heap priced on paper at 3.0-5.2 us/draw saved, leaving 6.5-8.5 us; 3 us needs recording off the command-processor thread (2026-11-12, design)
  - [Shader ALU contracts](bringup/shader-alu-contracts.md): scalar min/max SCC, RPI VOP3, f32 min/max zero rule, sin/cos in turns, V_SUB_CO_CI_U32, f64-to-integer saturation fixed; RPI/FLR saturation and rounding, FP32 input denormals and F64 e64 follow-up (2026-11-17); OMOD div:2 underflow keeps its sign (2026-11-21)
  - Guest primitive reset ignored (no all-ones index seen); host restart slow on ANV, excluded as a reuse lever (2026-11-19, open)
  - 3D-to-compute switches cost about 7 us each on ANV, about 1 ms per frame at 60-80 alternations (2026-11-19)
  - Wave32 lane-mask demand: a VALU mask read as an SGPR pair hid a live high word; split parts skipped rendezvous and the GPU job timed out (2026-11-19, fixed on t247; 8-lane wave32 parts after it)
  - Shader identity followed texture data: loaded T#s merged by content and exact sampled formats split programs into dozens of modules; slot-keyed merge and numeric class (2026-11-21, fixed)
  - Samplers paired with views by slot number: a 2D load sharing the sampler's slot hid the 3D view it samples, so CLAMP_Z became repeat and near fog lookups wrapped to the far slice (2026-11-21, fixed)
  - Fragment transport parameters overlapped the vertex push constants: every transported draw with vertex user data failed its bands silently; record reservation by one atomic add cut capture from 33 to 0.45 ms per band; the shade split by the guest register rule cut 57.6 to 6.8 ms per frame; single-primitive bands and per-subgroup counters brought the patched renderer to 31-33 fps in light gameplay (2026-11-22, fixed; failure flag never read, depth-copy lead open)
  - Program-relative loads translated through a window resolved at bind: the intro pixel programs skip the address walk for loads inside the table entry holding the program base; intro about 25.9 -> 27.5 fps, heavier stretch not re-measured (2026-11-22, measured)
  - Dead-guard elision follows vector relative reads: 591 -> 319 EXEC selects and 124 -> 118 live registers in the hottest intro program, still SIMD8; branch wrapping and M0-keyed variants excluded (2026-11-22, measured statically)
  - Lane reductions whose temporary is reused before the reads: both deferred-lighting pixel programs now run as native partial waves instead of fragment transport; dunes 26.7-27.7 -> 33.6-34.7 fps, median 27.7 -> 33.7 (2026-11-22, fixed)
  - Own EXEC bit under WQM of a quad-gathered tested mask: own-bit selects 450 -> 35, 440 -> 273, 361 -> 195 in three hot pixel programs, the first now SIMD16-capable; dunes dust seconds unchanged, no fps claim (2026-11-22, measured)
  - Split-wave LDS order between fields of one lane slot: the per-draw geometry front drops from 79 to 24 barriers; front costs 2.5-2.7 ms per frame without per-dispatch flushes (11.5 ms was a serialized draw-granularity sum); travel-tunnel stretch GPU-bound in render-pass chunks; dust frames not yet ranked without flushes; no fps claim; entry-block address defect fixed (2026-11-22, measured)
  - Uniform branch around the swizzled buffer address: dust simulation 3 % slower at equal element counts, excluded; dust frames led by two pixel programs (13.5 of 34.8 ms serialized) (2026-11-26, excluded)
  - Program-relative scalar tables read through the program window: 63 loads on 6 particle programs fit the window and read it directly (alignment inferred from the guest code); the two heaviest particle draws 14-16 % cheaper at equal vertex counts (coverage not controlled); no dust fps change established in one quiet run (2026-11-26, measured)
  - Dust compute programs: the hottest one inlines its address lookup at 145 call sites (146 loops, 624 spills); compute is 15.3 of 52.2 ms serialized, but the worst dust frames are led by the particle pixel program (+17.8 ms), and the lookup share is not priced (2026-11-26, measured; open)
  - Acm FFT and convolution reverb: the six entries one title imports are bound and computed on the CPU; transform scale, sign, fp16 and history conventions are inferred and stay internal while IR blocks come from the bound FFT (2026-11-28, implemented)
  - Waterfall moves narrowed by the values of their lane index: sixteen unlowered loops (the guest's `s_andn2` between the moves) made a 3 MB compute module that never finished compiling; all lower now, no precompile wait through 75 s on that title (2026-11-28, fixed)
  - Resource level counts past the 1x1 level and Standard256B storage chains: layouts accept the declared `max_mip`, host images stop at 1x1; tile-1 storage chains keep one host mip per level (2026-11-28, fixed)
  - Leads from another implementation's change list: event-flag poll back-off excluded; file reads into tracked pages and repeated upload checks already covered (2026-11-10, excluded; open leads)
  - [Temporal upscalers decision](bringup/temporal-upscalers-decision.md): no DLSS/XeSS now; temporal inputs first, FSR 2 before proprietary SDKs (2026-10-29, decided)
  - Street scene of GTA San Andreas DE: recycled-memory links, reloaded V#s, gather4 lanes, wave64 LDS order (dot grid); capture layout race, HUD and Arc device loss open (2026-11-05, fixed; open items)
  - Layered depth-only passes, transport LDS, sample_cd over discard copies, textures around depth slices; compile stalls and street corruption (2026-11-05, fixed; open items)
  - Buffer format decode by constant table: driver compile cost cut, bit-identical on ANV and RADV; layered depth is the next stop (2026-11-05, fixed; open item)
  - Fragment transport clear-once and uncompressed exports; driver pipeline-compile frontier and intermittent render-engine reset (2026-11-05, fixed; open items)
  - Builder's Journey bring-up contracts: two-channel targets, sample_l 3D/array address, thin 3D mips, quiesce hold; shade-compile frontier (2026-11-05, fixed; open items)
  - Format stores, two-channel ALT targets, LDS loads and stencil logic ops fixed; PC clear-state defaults excluded; outside proposals reviewed (2026-11-05, fixed; excluded; open leads)
  - Truncate, munmap, setenv and DMA copy contracts; Windows cancel; three proposals excluded (2026-11-05, fixed; excluded; open lead)
  - Windows collector context requests, host lock waits, FFmpeg, SysV exports, scanf and reserves (2026-11-04, fixed; open items)
  - Windows strict sweep: thread exit, write leases, pipeline cache, host paths (2026-11-04, fixed; open items)
  - Windows host memory queries, mappings, test build and agent runner (2026-11-04, fixed; open items)
  - Windows host code on guest stacks overflowed its native stack (2026-11-04, fixed)
  - Guest `fprintf` read past its buffer and `strto*` dropped range errors (2026-10-30, fixed)
  - Intermittent boot crashes on a NULL guest pointer (2026-10-31, F.I.S.T. traced to a guest race 2026-11-02)
  - Guest mspaces fragmented and reported freed memory as in use (2026-10-30, fixed)
  - Small `DMA_DATA` stores behind a consolidated wait retire it first (2026-10-27, fixed)
  - Storage objects bound over imported guest pages (2026-10-30)
  - Descriptors loaded from guest tables and the AMD matrix (2026-11-02)
  - Open: PPSA01341 - Demon's Souls stalls at boot, parked (2026-10-29, boot cost fixed 2026-11-02)
  - Open: index objects over pending storage (2026-10-27, found by inspection)
  - Open: `KYTY_DUMP_VIDEOOUT` stops on a display image without a guest address (2026-10-27)
  - GDS backing shared across queue families (2026-10-26)
  - Render-target scaling on the AMD integrated GPU (2026-10-25)
  - Vertex objects cover the declared stream (2026-10-24)
  - In-memory database name ends with an empty parameter list (2026-10-24)
  - Range-cache span index links slots in place (2026-10-24)
  - Storage page generations are read only for an upload (2026-10-24)
  - Range-query caches invalidate only overlapping spans (2026-10-24)
  - Dirty-page tracker admits 4 GiB of live ranges (2026-10-24)
  - Physical device-address scans visit only partly imported ranges (2026-10-24)
  - Object range queries indexed by block size (2026-10-24)
  - Device-address registry changes without whole-registry walks (2026-10-24)
  - Restored retired tracker pages keep no identity (2026-10-24)
  - Release-ordered snapshot lists instead of trees (2026-10-24)
  - Attachment writes keep their own materialization (2026-10-24)
  - Descriptor set trim order and descriptor-miss attribution (2026-10-24)
  - Transient snapshot pool: covering vertex snapshots and expiry (2026-10-24)
  - Fishing title CP cost per draw and an excluded usage memo (2026-10-24)
  - Compute queues on a compute-only family (2026-10-24)
  - Early submissions at least half a millisecond apart (2026-10-24)
  - A draw after a dispatch starts a new command buffer (2026-10-23)
  - Guest-window searches skip occupied spans (2026-10-23)
  - Proven one-word buffer fills recorded as transfer fills (2026-10-23)
  - Crash evidence read only for a reported fault (2026-10-23)
  - Direct-memory windows imported as pinned dma-bufs (2026-10-23)
  - Populated direct-memory pages read from the backing's extents (2026-10-23)
  - `sceKernelSleep` sleeps whole seconds (2026-10-23, found by inspection)
  - Stencil test without a stencil format (2026-10-23)
  - Collector context requests delivered only at safe points (2026-10-23)
  - Transient snapshots shared by a command pool's command buffers (2026-10-23)
  - A graphics submit returns after its batch is decoded (2026-10-23)
  - Compute ring runs copied in bytes across the ring end (2026-10-23)
  - Decoded video frames delivered after a decode error (2026-10-22)
  - Recorded work submitted while the GPU queue is idle (2026-10-22, corrected 2026-10-23)
  - Per-draw shader resource scans memoized by layout and instruction class (2026-10-22)
  - Host-only UCONFIG codes in indirect register blocks (2026-10-22)
  - Depth array slices addressed and sampled as arrays (2026-10-22)
  - Color CMASK fast clears and the eliminate pass (2026-10-22)
  - Shader decoder refuses unimplemented encodings (2026-10-22)
  - Output modifiers on vector results (2026-10-22)
  - Command processor cache events and acquires decoded generally (2026-10-22)
  - SW_64KB_R_X addressed by surface coordinates, 16-byte elements (2026-10-22)
  - HLE trace lines formatted only when emitted (2026-10-22)
  - Relocation protection round trips at module load (2026-10-22)
  - Depth-reference samples over a storage-detiled view (2026-10-22)
  - Shader translator: GDS writes in split and native compute waves (2026-10-22)
  - Shader translator: paired wave64 layout removed (2026-10-22)
  - Shader caches: whole-title SPIR-V store and versioned compute recipes (2026-10-22)
  - Shader translator: split geometry pass and compute row DPP (2026-10-22)
  - Shader translator: float contraction and coherent loads (2026-10-22)
  - Depth sampling: integer reads and dropped pending clears (2026-10-22, found by inspection)
  - EXECZ skip over a join shared with an outer branch (2026-10-20)
  - Descriptor churn and frame hitches on Intel (2026-10-19)
  - Open: WAIT_REG_MEM poll address 1 crashes the command processor (2026-10-17)
  - Index snapshots over linked surfaces (2026-10-17)
  - Same-queue storage published on the device before guest-address reads (2026-10-17)
  - Review findings recorded for later (2026-10-17)
  - Uncompressed standard 64 KiB mip chains (2026-10-16)
  - Pixel ADD_TID spill slots across control flow (2026-10-16)
  - Compares that overwrite their own scalar source (2026-10-16)
  - IME panel text without an open panel (2026-10-16)
  - Four-byte render-target micro tile (2026-10-16)
  - Unread vertex snapshot tails (2026-10-16)
  - Index snapshots over idle writable storage (2026-10-16)
  - Materialization-cache clean ranges per draw (2026-10-16)
  - Descriptor-set recycling and deferred-release drain in dense gameplay (2026-10-16)
  - Vertex shader identity limited to attribute dwords the program loads (2026-10-16)
  - Transient snapshot entry ceiling in dense passes (2026-10-16)
  - Service plugins identified by their declared module name (2026-10-16)
  - Image reads through an all-zero descriptor (2026-10-16)
  - Alpha-only stores to one-channel storage images (2026-10-16)
  - Physical ranges withdrawn while device addresses are prepared (2026-10-16)
  - Read-only snapshots over written-back writable buffers (2026-10-15, excluded)
  - Save data directory search patterns (2026-10-15)
  - Guest thread-pointer loads without the TLS handler lock (2026-10-15)
  - Conditional command-buffer branch (2026-10-14)
  - Command-processor per-draw costs: armed ranges and descriptor reuse (2026-10-14)
  - Static pointer-table resource plans: no measured gain (2026-10-14, excluded)
  - Font library: guest outline rasterization (2026-10-14)
  - Runtime-built typed buffer descriptors (2026-10-12)
  - Command-processor costs after render pass continuation (2026-10-12)
  - Render pass continuation across draws (2026-10-12)
  - Depth-only compute HTILE clears (2026-10-12)
  - Render-target demotion under the RenderTargets scope (2026-10-12)
  - Offscreen render-target scaling, opt-in (2026-10-12)
  - Bounded descriptor-set cache (2026-10-12)
  - FSR 1.0 presentation upscaling (2026-10-12)
  - Indexed physical mapping lookup (2026-10-12)
  - Shared physical device-address windows (2026-10-12)
  - Native wave32 compute in whole host subgroups (2026-10-12)
  - Physical device-address imports in whole blocks (2026-10-11)
  - Guest device-address imports and per-submit cost on RADV (2026-10-11)
  - Range-query cache invalidation through compact spans (2026-10-11)
  - Table-loaded comparison samplers paired by instruction (2026-10-11)
  - Dynamic scalar-load spans memoized per program (2026-10-11)
  - Instruction type names resolved once (2026-10-11)
  - Materialization range scans per draw: excluded (2026-10-11)
  - Index buffer objects through the mapping: excluded (2026-10-11)
  - AJM batch input budget (2026-10-11)
  - AJM combined resample markers (2026-10-11)
  - Vertex buffer objects without a staging fence (2026-10-11)
  - Atomic container reference counts (2026-10-11)
  - Vertex snapshots from the first fetched record (2026-10-11)
  - Per-draw scan costs (2026-10-11)
  - Descriptor-set reverse index (2026-10-11)
  - Transient tail clearing (2026-10-11)
  - Range-filtered label fence snapshots (2026-10-11)
  - Per-program shader resource analyses (2026-10-11)
  - Materialization range invalidation (2026-10-11)
  - Dirty-tracker identities revoked by unmap (2026-10-11)
  - Physical view index and residency sweeps (2026-10-11)
  - Per-draw vertex-stream reader scan (2026-10-11)
  - Guest physical memory on host-pointer-restricted drivers (2026-10-11)
  - ATRAC9 decoder checkpoint (2026-10-11)
  - Contract-closure checkpoint (2026-10-10)
- [Cross-title history (through 2026-10-09)](bringup/history.md)
  - Dirty-page lookup and admission during a camp transition (2026-10-09)
  - Contract-closure validation checkpoint at translator127 (2026-10-09)
  - Historical contract-closure validation checkpoint at translator126 (2026-10-09)
  - Interop integration and single-precision MODE contracts (2026-10-09)
  - Classic runtime and input boundaries (2026-10-08)
  - Bounded secondary blend translation (2026-10-08)
  - Shared runtime and resource contracts (2026-10-08, bounded validation)
  - Portable resource completion (2026-10-08)
  - Flexible snapshot lifetime and standard math (2026-10-08)
  - Publication selection and held contracts (2026-10-09)
  - Loading regression under expanded dirty-page admission (2026-10-09, unresolved)
  - Four-front verification (2026-10-08, bounded; acceptance still open)
  - Open source-audit findings (2026-10-08)
  - Recursive mutex condition waits (2026-10-08)
  - Publication regression containment (2026-10-08)
  - Publication validation snapshot (2026-10-08, startup and short routes)
  - Publication blockers from the expanded inventory (2026-10-08)
  - Implicit sampling preserves volume coordinates (2026-10-07)
  - Two Unity titles reach their menus and gameplay (2026-10-07)
  - Integration tests link again (2026-10-06)
  - Storage uploads and physical residency (2026-10-06, guest verified)
  - CPU/GPU overlap and per-draw cost (2026-10-05, guest verified)
  - Performance, new-title repairs and add-on content (2026-10-04, guest verified)
  - Title runtime repairs (2026-10-04, guest verified on seven of eight titles)
  - NGG passthrough front width neutrality (2026-10-03, CPU verified; strict run advances)
  - Writable 3D images, linear volumes, fragment mask flow and the full vertex front (2026-10-03, CPU verified; strict run stalls)
  - First-draw metadata contract (2026-10-03, observation only)
  - Vertex-wave admission frontier (2026-10-03, passthrough program captured)
  - Export operand-tail correction (2026-10-03, CPU and strict advancement verified)
  - Integrated contract corrections (2026-10-02, intermediate evidence)
  - Pad, keyboard and mouse record contracts (2026-10-03, CPU verified, not gameplay)
  - Debt resolution and compute-wave contracts (2026-10-02, CPU verified, not gameplay)
  - Shader float-mode bits (2026-10-02, partial implementation)
  - Arithmetic lowering and cached-module validation (2026-10-01, not gameplay)
  - Fragment wave compiler (2026-09-29, compiler and GPU replay verified)
  - Cold compute compilation capacity (2026-09-29, unresolved)
  - Per-array descriptor layouts (2026-09-29, strict compile progress)
  - Immutable resource-index specialization (2026-09-30, strict compile progress)
  - Descriptor-array feature admission (2026-09-29, unresolved)
  - Loaded image resource lifetime (2026-09-29, compiler verified)
  - Paired wave primitives (2026-09-29, GPU replay verified)
  - Vulkan 1.4 baseline (2026-09-29, opening image verified)
  - Dispatch address preparation timing (2026-09-29, native verified)
  - Compute wave-analysis preparation cost (2026-09-29, bounded verified)
  - Compute dispatch input preparation (2026-09-29, bounded measured)
  - Metadata descriptor liveness preparation (2026-09-29, bounded measured)
  - Sparse physical residency query (2026-09-29, not gameplay)
  - Exercised custom pixel interpolation gap (2026-09-29, unresolved)
  - Storage write-back dependency retry (2026-09-29)
  - Register-default lookup and context restoration (2026-09-29)
  - Title-transition admission (2026-09-29, not gameplay)
  - Image atomic and class translation (2026-09-29, compiler verified)
  - Integer value references (2026-09-29)
  - Zero-LOD HDR sample observation (2026-09-29, not gameplay)
  - JSON value lookup and assignment (2026-09-29, not gameplay)
  - Unsupported-swizzle diagnostic (2026-09-29, corrected 2026-10-02)
  - Mixed sampled-image numeric selection (2026-09-29, compiler verified)
  - Residency preparation cost (2026-09-29, not gameplay)
  - Pixel NULL export admission (2026-09-29, not gameplay)
  - Media file replacement callbacks (2026-09-29, not gameplay)
  - Async DMA argument layout and counter reset (2026-09-29, not gameplay)
  - Physical aliases across CPU protection boundaries (2026-09-29, not gameplay)
  - Guest-address imports creating their own residency (2026-09-29, not gameplay)
  - Raw render alias composition and explicit mip fetch (2026-09-29, not gameplay)
  - Scalar and vector lowering, RGBA16 storage, and mixed image ownership (2026-09-29, not gameplay)
  - Depth mip storage views, D16 arrays, and paired compute frontier (2026-09-28, not gameplay)
  - Bounded storage-image overwrite and next mixed alias (2026-09-28, not gameplay)
  - Strict compute/storage and libc string frontier (2026-09-28, not gameplay)
  - Generic wave64 compute frontier (2026-09-26, not gameplay)
  - Paired compute admission frontier (2026-09-22, not gameplay)
  - Latest startup shader frontier (2026-09-22, not gameplay)
  - Process allocator startup (bounded repair, not gameplay acceptance)
  - Nested arenas and AudioOut2 startup (bounded repair)
  - Original reference workload

## Mission

Kyty is an experimental PlayStation 4 and PlayStation 5 emulator. This fork is
bringing the PS5 path from early execution to correct, interactive rendering
while preserving a design that can run on macOS, Linux, and Windows and on AMD,
Intel, NVIDIA, and Apple GPUs.

Accuracy comes before superficial progress. A frame that is merely non-black,
a process that survives because unsupported behavior was ignored, or a build
that succeeds without exercising the runtime is not compatibility.

## Non-negotiable invariants

1. **Evidence before code.** Reproduce the problem, identify the first strict
   failure, and trace the bad state to its producer before editing.
2. **Never invent guest behavior.** Do not guess NIDs, ABI signatures, packet
   layouts, register meanings, formats, tiling, alignments, or return codes.
3. **One behavior, one implementation.** Direct and indirect encodings of the
   same GPU state share a decoder. Resource sizes, offsets, and pitches come
   from one layout model consumed by every caller.
4. **No behavioral fallbacks.** Never continue with assumed RGBA8, linear
   tiling, default success, skipped state, placeholder shaders, or fabricated
   resources. Unsupported behavior fails with enough evidence to implement it.
5. **Capability-driven rendering.** Select Vulkan strategies from features,
   limits, formats, queues, and extensions. Vendor IDs are diagnostic data, not
   policy switches.
6. **Keep platform code at the boundary.** OS-specific memory, exceptions,
   threads, windows, surfaces, controllers, and dynamic loading stay in focused
   platform modules. Guest HLE and GPU semantics are platform-neutral.
7. **Do not regress the working frontier.** Preserve existing execution,
   rendering, input, and build behavior unless a test proves that behavior is
   itself incorrect.
8. **Report reality.** Distinguish verified behavior, captured evidence,
   hypotheses, and untested assumptions in code reviews and handoffs.

## Investigation and advancement methodology

This section is the practical operating system for agents and humans advancing
the PS5 path. It does not replace the invariants above; it explains *how* to
obey them day to day. Speed without this loop is noise.

### Core principle: one frontier, one failure, one hypothesis

Compatibility is a chain. The only unit of progress is **advancing the first
strict failure** while preserving everything behind it. Parallel “also fix”
branches, multi-hypothesis edits, and opportunistic refactors inside an open
failure destroy the signal that the next run is comparable.

Before any code change, answer out loud (or in the session handoff):

1. **What is the current verified frontier?** (last place the title runs without
   diagnostic flags)
2. **What is the first strict failure after that frontier?** (exact file, line,
   values)
3. **What single producer created the bad state?** (encoder, parser, HLE ABI,
   layout, resource update—not only the assertion that fired)
4. **What one falsifiable hypothesis will I test next?**
5. **What evidence would prove the hypothesis wrong?**

If any answer is missing, investigate first. Do not edit.

### How plans are formed

Plans are ordered checklists, not wish lists:

1. **Baseline** — clean tree, known HEAD, green focused tests, working build.
2. **Reproduce** — strict run of the private fixture; capture the *first* fail
   completely under an untracked scratch directory.
3. **Classify** — HLE/ABI, PM4 encode, PM4 parse, surface layout, GPU memory
   relation, shader, VideoOut, sync/label, or host Vulkan.
4. **Hypothesize** — one cause, expected packet/state delta, success criterion.
5. **Test-first** — smallest deterministic fixture or unit test that fails for
   that cause.
6. **Minimal implement** — only the behavior the test (and capture) require.
7. **Verify** — focused green, then strict re-run; expect the same or a *later*
   frontier.
8. **Commit or revert** — commit evidenced behavior; revert failed experiments
   before trying the next hypothesis.
9. **Handoff** — frontier note: previous fail, new fail or checkpoint, residual
   hypothesis, no private paths.

Do not plan modularization, performance campaigns, or multi-NID sweeps while a
strict post-Play (or earlier) blocker is open. Delivery order below is absolute.

### Focus before advancing

- **Stay on the first failure.** Logs after a crash are often wreckage, not
  new work items.
- **Name the seam.** Touch only the module that owns the bad contract
  (e.g. packet encoder vs CP parser vs GpuMemory update). Cross-cutting drive-bys
  are out of scope for that cycle.
- **Prefer producers over symptoms.** A null WaitRegMem address is fixed by
  finding who should write the address (guest patch HLE, adjacent ReleaseMem,
  encoder contract)—not by making the waiter skip null.
- **Freeze working behavior.** If menu reach, flips, or focused tests regress,
  stop and undo before inventing a second fix.
- **Reject “make it continue” patches.** Silent success, assumed RGBA8, linear
  tile, or fabricated labels without a documented encode/execute contract are
  not progress.

### Investigation loop (read-only until evidence is enough)

1. **Baseline comparison**
   ```bash
   git status --short
   git log -5 --oneline --decorate
   ninja -C _build_macos fc_script
   ```
2. **Strict reproduce** (no `KYTY_BRINGUP_*`, no legacy stub/permissive flags):
   ```bash
   _build_macos/fc_script scripts/run_guest.lua "$KYTY_GUEST_ROOT"
   # Optional silent runner for speed; record that logging was Silent.
   ```
3. **Capture the full fail** outside Git: message, file:line, PM4 header/body,
   register values, submit id / command offset when available, and whether
   AUTO_CROSS or other diagnostics were set (diagnostics never count as
   acceptance).
4. **Map encode → execute.** For GPU issues, locate:
   - HLE builder in `Graphics.cpp` (guest call, arguments, returned pointer)
   - Packet dwords at encode time
   - Whether the guest patches later (`GetDataPacketPayloadAddress`, EopPatch,
     direct stores through the returned header)
   - CP parser in `GraphicsRun.cpp` and the values at execute time
5. **Use Silent vs Console deliberately.** `PrintfDirection = Silent` is for
   wall-clock and long runs; it hides HLE prints. For encode/patch sequences,
   use Console or temporary `stderr` probes that do not depend on Printf, then
   **delete probes before commit**. To surface the diagnostic dumps (shader
   dumps, command-processor traces) that are compiled as `KYTY_LOG_DEBUG`, set
   `PrintfLevel = Debug` in the config; `Error`/`Warn`/`Info`/`Debug` mirror the
   severity gates used by other emulators. The gate is a single relaxed atomic
   read, so a level that does not pass costs nothing.
6. **Compare working vs failing forms.** Same export with non-null address
   earlier in the run is ABI evidence; a post-Play null pair is a different
   contract to explain, not a free pass to invent addresses.
7. **Consult references only for names and patterns.** Public references may
   inform vocabulary and architecture, but every PS5-specific claim must
   reappear in a local capture or test. No incompatible code paste.

### Hypothesis and trial-and-error discipline

Trial and error is allowed; **uncontrolled** trial and error is not.

| Rule | Practice |
| --- | --- |
| One variable | Change a single contract (offset, accepted bit, opcode case). |
| Falsifiable | “If PayloadAddress returns cmd+1 for WaitMem, guest patches non-null.” |
| Time-box | If the capture does not move after a clean experiment, stop and re-classify. |
| Revert failed experiments | Do not stack dead ends; `git diff` should only show the live hypothesis. |
| Record negatives | “Return payload not header breaks SizeDw” is permanent evidence. |
| Prefer structure over silence | Unknown stays `EXIT` / guest error with body dump, not success. |

When a hypothesis fails, write one line: *hypothesis, observation, next
hypothesis*. Then remove the code from that experiment before coding the next.

### Debug and execution tactics

- **First failure only.** Fix order is boot → logos → menu → Play/load →
  gameplay. Never jump ahead because a later log line looks interesting.
- **Encoder dump vs CP dump.** Print or test packet dwords at HLE return *and*
  at parser entry; many bugs are “guest never patched” vs “parser wrong layout.”
- **Adjacent packets.** ReleaseMem/WaitRegMem, WaitFlipDone neighbors, and
  SizeDw residual registers (pointer arithmetic at ±packet size) often explain
  deferred address fills.
- **Return-value contracts.** Gen5 builders often return the **packet header**
  for SizeDw / EopPatch. Returning a mid-packet payload pointer can “fix” a
  store test and break SizeDw—prove return use from capture.
- **Thread races.** Render-thread IndexBuffer update vs CP-thread WaitRegMem
  can both be real; fix the first process exit, then re-run for the next.
- **Input.** `KYTY_AUTO_CROSS` is discovery only. Acceptance needs real edges
  or an explicitly recorded non-claim.
- **Performance.** Never compare FPS under Console logging to Silent; record
  logging mode, resolution, and shader-cache state.
- **Translator experiments.** Run a build with an uncommitted or experimental
  shader translator, and each arm of a translator A/B, only with its own
  private `KYTY_SPIRV_CACHE`. A stored module's identity covers the
  translator version, not the generator text, so modules written by such a
  build load into later runs of the committed translator.
- **Scratch evidence.** Save logs under untracked `_scratch_playable/` or a
  session scratch dir. Never commit guest paths, screenshots, or raw
  multi-megabyte logs.

### Red → green → strict

For every semantic change:

1. **Red** — add or extend a unit test with sanitized PM4/HLE args that fails
   for the missing contract.
2. **Green** — implement the minimum; focused filter passes.
3. **Strict** — rebuild `fc_script`, rerun the private fixture, confirm the
   old fail is gone and no earlier fail returned.
4. **Regress** — re-run GraphicsPackets/GraphicsState (and other touched
   suites). Unfiltered full suite may include a historical date-dependent test;
   do not use it to hide new failures.
5. **Commit** — message describes emulator behavior only
   (`fix(graphics): …`), no fixture identity.

If strict does not advance, the change is not done—even if unit tests pass.

### What “done” means for one cycle

A cycle is complete when **either**:

- **(A) Frontier advanced:** the previous first fail no longer occurs under
  strict flags; a new first fail or a stable checkpoint is captured; focused
  tests pass; change is committed; or
- **(B) Blocker documented:** evidence is insufficient to implement without
  inventing; the fail remains structured and informative; capture and
  residual hypothesis are recorded; temporary probes are removed.

“Process survived” or “non-black frame once” without a strict, flag-free path
is not done.

### Anti-patterns (do not do these)

- Editing while the fail is unreproduced on the current HEAD.
- Multiple hypotheses in one commit.
- Keeping a failed experiment “just in case.”
- Broad renames/refactors on an open compatibility blocker.
- Vendor or OS branches inside guest decode/layout.
- Claiming playability with AUTO_CROSS, stubs, or permissive GPU skips.
- Leaving permanent dual implementations or feature-flagged legacy paths.

### Multi-title bring-up

When switching private fixtures (or adding a second root):

1. Keep each title’s root in an **env var only** (`$KYTY_GUEST_ROOT` or a second
   untracked env). Never write absolute private paths into tracked files.
2. Re-capture the first strict fail for **that** title; do not assume the other
   title’s frontier applies.
3. Prefer HLE exports that are **named and sized** (measure APIs, standard libc)
   before open-ended stubs. Unknown Share/Ampr NIDs may log arguments and return
   success only when that is the smallest way to reach the next evidenced fail—
   document residual name/ABI debt in scratch, not as playability claims.
4. After any dependency bump (SDL, etc.), re-run **both** focused unit filters
   and the primary title’s strict path before claiming no regression.

### Vendored dependency bumps

- Prefer official upstream releases into `source/3rdparty/` behind the existing
  CMake wrappers (static SDL, etc.).
- **One high-impact dep at a time** (SDL first). Rebuild `fc_script`, focused
  tests, then the primary strict fixture.
- Hold Vulkan headers and other ABI-sensitive pins unless MoltenVK/runtime is
  revalidated. The host layer uses the vendored static SDL 3.4 (SDL2 was
  removed); SDL environment variables use the SDL3 names (`SDL_AUDIO_DRIVER`,
  `SDL_AUDIO_DISK_OUTPUT_FILE`, `SDL_VIDEO_DRIVER`).
- Commit messages: host/build behavior only (e.g. `build(host): migrate the
  host layer from SDL2 to SDL 3.4`), never private title names.

## Current status and verified frontier

The latest regression sweeps below are the frontier a strict run must not
fall below. Per-title state is in the files listed under "Where records
live".

### Strict boot matrix after the open-world bring-up push (2026-11-28)

- **Setup.** `perf/bvh-liveness` at `a1926b57b` (translator 265), Intel Arc
  A770, Mesa ANV, `kyty_agent games-matrix --mode strict`, one title at a
  time, 90 s total deadline, 20 s stability window, 60 fps present limit,
  no input route.
- **Result.** All ten reached `interactive` with child exit 0 and 900-1200
  presents: the card game, the bug platformer, the racing title, the
  fishing title, the roguelike platformer, the watercolour platformer, the
  well platformer, the preschool title, the sandbox title and the robot
  platformer.
- **Not covered.** No scripted route survives on this host, so gameplay
  scenes and the robot platformer's dunes frame rate were not re-measured.

### Regression sweep for the 2026-10-19/20 role-playing changes (2026-10-20)

- **Setup.** Intel Arc A770, Mesa ANV 26.2.5, strict bounded runs with the
  scripted routes, one instance at a time, temporary diagnostics removed.
- **Eight-title set.**
  - All eight ran their whole window without a fatal stop: the card game
    (150 s), the bug platformer (200 s), the racing title (200 s), the
    fishing title (200 s), the roguelike platformer (120 s), the watercolor
    platformer (120 s), the well platformer (100 s) and the preschool title
    (90 s).
  - Final captures render as in the previous sweep; the differences are
    route positions.
  - A repeat of the racing title exited cleanly (status 0, no error) after
    107 s while racing. The fishing title showed the same silent exit once
    before these changes. The cause is not known.
  - The racing route reaches the race at about 104 s, as in the
    2026-10-19 09:22 run. One earlier run reached it sooner by another menu
    path.
- **Role-playing title.** Twelve story runs on 2026-10-20, across builds
  with and without the alias lookup change:
  - Four held 300 s and reached the ship scene; the one on the final tree
    ran it at about 16 fps.
  - Five lost the device.
  - One stopped on the stale boot target (see "the environment cube read
    its cleared storage alias").
  - One stopped on `unsupported sampler coordinate lowering`
    (`GraphicsRenderPipeline.cpp`) for an S# with mirror-clamp modes
    (`clamp=6,7,6 mirror_clamp_enabled=1`, words `5e6f15be 00000032
    0000000d 08700f00`). Open: that lowering is not implemented.
  - One crashed inside a temporary dump that read a retired image.
- **Gates.** `check_emulator_boundaries.py source --strict` and the
  graphics-table, boundary-fixture and detile-SPIR-V ctest gates pass. The
  focused graphics unit suites pass (896 tests).
  The playable regression cannot run on this host: it has no private
  profile or guest root.

### Main regression sweep after the #18 merge (2026-10-17)

Build: `main` at 71814344, strict runs, one title at a time, scripted input
routes, 100-240 s each. Hosts: Intel Arc A770 (Xe KMD, Mesa) and the AMD
Raphael iGPU (RADV, 2 CUs). Frame rates are frames between two native
captures divided by the seconds between them, taken in the gameplay window;
single `status` samples are instantaneous and swing widely (an earlier
"86 fps" for the atmospheric platformer was such a sample; its gameplay
window averages 59-61 fps on Intel and 30-31 on AMD on both builds).

No title regressed against its previous strict run. Reached gameplay on
Intel: card title, platformer pair, racing title, Unity fishing title, beat
'em up, sandbox title, roguelite action platformer, watercolour platformer,
isometric roguelike, gothic action platformer, dream platformer, zoo title,
preschool Unity title, pixel exploration title, artillery title, roguelike
dungeon crawler and tower-defence title. The ninja platformer's generic route
stops at its title screen, the anime fighting title stays in its story intro
and the role-playing title reaches the traveler selection, as before.

Open defects found by the sweep, none of them caused by the merge:

- Intermittent early stall (both hosts). Presents stop with no fatal error
  and `phase=stalled`: the ninja platformer on Intel at frame 3812, the
  gothic action platformer on AMD at frame 391. The rerun of each reached
  its usual state (2 stalls in 45 runs). No live evidence yet: the harness
  queried the agent only after exit. Next evidence: `threads`,
  `sync-waits` and `events` taken while `phase=stalled`.
- Gothic action platformer, AMD only: every capture is black for 240 s while
  the title runs at 53-64 fps in `phase=interactive`; one capture shows a
  single large grey triangle. Intel shows gameplay on the same route. First
  AMD run of this title, so there is no AMD baseline. Evidence so far:
  both hosts present `B8G8R8A8_SRGB` 1920x1080 and the AMD frames are RGB
  zero, so readback is not the cause. The grey triangle is a flat white
  triangle with one vertex at the screen centre and two at the right corners,
  a fullscreen pass with one collapsed vertex. The translated SPIR-V of every
  shader is identical on both hosts except for baked guest-address
  constants, so the difference is in how the host runs the same module.
  `RADV_PERFTEST=gewave32` and `gewave32,pswave32,cswave32` kept the screen
  black (stages whose subgroup size Kyty pins to the guest wave are not
  affected by that variable), but those runs came after the gfx ring timeouts
  described below, so this exclusion is void until it is repeated on a
  freshly booted host. The geometry shader synthesizes the
  guest NGG wave info (`s3`) and `exec` from the host subgroup ballot; next
  evidence: the fullscreen vertex shader's per-lane `gl_VertexIndex`,
  `gl_SubgroupInvocationID` and output position on AMD for one draw.
- Excluded: the artillery title's white and blue terrain on AMD is a
  randomly generated arctic map (falling snow, different team names), not a
  colour error; the Intel run drew a stone map. Compare like for like before
  treating a terrain difference as a defect.
- Puzzle title and role-playing title, AMD only: device lost
  (`vkQueueSubmit` result -4) on queue 8. On Intel the puzzle title stalls at
  boot frame 332 without a capture, as in all earlier runs.
  Update 2026-10-17: the puzzle title's two causes are fixed; the
  role-playing title's timeout is still open (see "Puzzle title on AMD: two
  causes of the gfx ring timeout" at the top of this manual).
- **AMD runs after a gfx ring timeout are invalid until the host reboots.**
  - What happened: the kernel log shows six `ring gfx_0.0.0 timeout` events,
    each followed by a ring reset and "device wedged, but no recovery needed".
    Five came from the puzzle title's run (05:35Z) and one from the
    role-playing title's run (05:38Z), the two device-lost runs above.
  - What followed: every later AMD run rendered wrongly while the title kept
    running. The card title, clean at 45-51 fps before the timeouts, gave
    only black captures at about 78 fps. The atmospheric sequel, which
    reached its start room cleanly before the timeouts, drew its intro, title
    card glyphs and first room as stretched, tilted polygons in two
    consecutive runs. Intel runs of the same binary in the same hour were
    clean.
  - The binary differed from the sweep build only by a diagnostic sink that
    is disabled without its environment variable, so the change is the host
    state, not the code. Confirmed on 10-17: after a full GPU reset the
    racing title rendered cleanly again with the same branch head.
  - Consequences for this sweep: the anime fighting title's AMD row was taken
    after the timeouts and must be repeated. So must the AMD runs behind the
    gothic platformer's `RADV_PERFTEST` exclusion. Its black screen itself
    predates the timeouts (05:16Z run).
  - Rule: before reading an AMD result, check
    `journalctl -k | grep 'ring gfx.*timeout'` since the last boot. Run titles
    that lose the device last in an AMD sweep, or alone.
- Role-playing title: a route that starts a new game now gets past the title
  and stops at a missing `ImageSampleCd` emitter (pixel stage) while loading.
  Its title screen background is flat magenta on Intel; earlier captures of
  that screen were dimmed by a loading overlay, so it is not known whether
  this is new.
- AMD routes: the input routes were timed on Intel, so on the slower AMD host
  the preschool Unity title ends in its pause menu, the tower-defence title in
  its name entry and the roguelike dungeon crawler in its dark first room.
  Their AMD frame rates are menu or intro rates, not gameplay.

## Architecture map

- `source/emulator/src/Loader/`: guest image loading, relocation, NID resolution,
  native-call trampolines, and exception integration.
- `source/emulator/src/Kernel/`: guest memory, direct/flexible allocation,
  pthreads, synchronization, files, and time.
- `source/emulator/src/Libs/`: HLE export registration and guest API contracts.
- `source/emulator/src/Graphics/Graphics.cpp`: PS4/PS5 command-buffer builders
  and AGC-facing exports.
- `source/emulator/src/Graphics/GraphicsRun.cpp`: PM4 parsing and normalized
  graphics-state updates.
- `source/emulator/include/Emulator/Graphics/HardwareContext.h`: normalized
  guest GPU state.
- `source/emulator/src/Graphics/GraphicsRender.cpp`: Vulkan resource binding,
  pipelines, draw/dispatch recording, and synchronization.
- `source/emulator/src/Graphics/ShaderParse.cpp` and `ShaderSpirv.cpp`: guest
  shader decoding and SPIR-V generation.
- `source/emulator/src/Graphics/Tile.cpp`: guest surface layout and addressing.
- `source/emulator/src/Graphics/Objects/`: Vulkan-backed resources and guest
  memory tracking.
- `source/emulator/src/Graphics/VideoOut.cpp` and `Window.cpp`: display buffers,
  Vulkan device/swapchain setup, and presentation.
- `source/lib/`: reusable host runtime, platform, threading, memory, filesystem,
  math, and script infrastructure.
- `source/unit_test/`: GoogleTest registration and deterministic fixtures.

Keep guest API decoding, guest GPU semantics, normalized state, Vulkan objects,
and host platform adapters conceptually separate even where legacy files still
contain more than one responsibility. Improve the seam being touched; do not
perform unrelated mass refactors.

## Auxiliary-agent handoff prompt

The following prompt is the canonical brief for an auxiliary agent. Give the
agent a private guest root through `KYTY_GUEST_ROOT`; never paste that path,
binaries, keys, save data, shaders, textures, screenshots, or logs into tracked
files or commit messages. Records name titles as `PPSA06084 - Superliminal`.

```text
You are a senior emulator/runtime engineer working inside the Kyty repository.
Your mission is to advance the strict PS5 runtime from the current controllable
gameplay frontier to stable, validated playability, then freeze that frontier
and only afterward perform carefully bounded modularization. Correctness,
evidence, portability, and preservation of working behavior outrank speed or
line-count reduction.

CURRENT FRONTIER

- Build works on Linux (`_build_linux`) and macOS (`_build_macos`); use the host
  you are on. Prefer Release + `PrintfDirection=Silent` for wall-clock.
- Vulkan device/swapchain, Gen5 shaders, indexed draws, VideoOut flips, logos,
  recognizable menu, Play/mode transitions, loading-card pixels, and
  controllable gameplay are exercised under strict flags. A reset 601-frame
  Release+Silent gameplay window reported 41.688 FPS with p50/p95/p99 frame
  times of 27/35/40 ms. Diagnostic controller input reached and moved through
  that scene; this proves the frontier, not formal acceptance or stable 60 FPS.
- In tree (do not regress): GpuMemory multi-parent (VB reclaim + surface link;
  Texture mixed parents; IndexBuffer-in-Texture link; WriteBack parent
  classify); GPU-owned RT layout preserve on Update; tile-27 size+4bpp detile;
  Gen5 EUD type-5; formats 14/29/56/71; multi-RT CB_SHADER_MASK; EXP Param5/6 +
  multi-MRT; structured SPIR-V loops; `v_cvt_i32_f32`; SDWA; SMEM dual-offset +
  variable SBuffer; image_sample dmasks 0x2/0x4/0xb; `ds_read2_b32`; null MRT
  discard tails; kill-enabled `EarlyZThenLateZ` late depth commit; NGS2
  extended max_voices.
- **First strict fail (re-capture on HEAD):** none observed through more than
  24,000 presents in the latest Linux Release+Silent strict run. The next
  structured EXIT or host fault is the process unit of work.
- **Visual frontier:** horizontal stripes and opaque sprite/prop rectangles are
  absent in a gameplay-era native capture. A bounded diagnostic route consumed
  sustained directional input for 180 presentations. Formal acceptance still
  requires a repeatable non-diagnostic controller route, one action beyond
  movement, stable presentation, and validation-clean output.
- **Later symptom only:** `ThreadFlag` bit `0x1` (mode `0x21`, 40 ms) with no
  observed Set. Never fabricate the signal. EventFlag live-handle registry
  (garbage → ESRCH) is not Set. Trace the producer after earlier GPU/shader
  aborts are gone.

IMMEDIATE OBJECTIVE AND SUCCESS CONDITION

Advance the strict post-Play path to **stable, correctly rendered 60 FPS
gameplay** without diagnostics or fabricated success. Formal acceptance must
use a real controller route, exercise movement plus another action, and remain
validation-clean. Process survival, diagnostic input, and HUD-only correctness
are not playability.

If dual-strict shows a process EXIT, that is first priority (GpuMemory, shader,
format, HLE). If the process survives but the world is wrong, treat that as the
rendering frontier: identify the first bad producer at the bound sample,
writer MRT, or consumer/composite boundary with capture evidence — do not
paper over it with permissive flags.

`ThreadFlag` remains deferred while earlier GPU/render issues dominate:

- one event named `ThreadFlag` is created with initial bits `0x0` in older
  captures;
- loading/wait mode `0x21` for bit `0x1` with 40 ms timeout was observed;
- do not Set the bit from Wait, timers, or the render loop.

PRIMARY ORDER OF WORK (DO NOT REORDER)

1. Reproduce the strict frontier with the current checkout and private fixture
   (`$KYTY_GUEST_ROOT` only; never name the title in commits).
2. Fix the first strict failure (re-capture on HEAD) with a documented
   hypothesis and a focused deterministic test or sanitized fixture.
3. Re-run strict execution and advance one failure at a time until the title
   reaches the first controllable gameplay scene under the playability table.
4. Prove real keyboard/controller press+release, movement both ways, one
   action, stable flips, correct geometry/colors, no device-loss, validation
   clean where available. Record Silent FPS + resolution + shader cache.
5. Freeze this working frontier with regression/characterization tests and a
   short evidence report (untracked scratch; no private paths in Git).
6. **Only after steps 1–5 pass and gameplay is reproducible from a baseline
   commit**, modularize oversized files one seam at a time. Every extraction
   must be behavior-neutral and must preserve the frozen gameplay evidence.
   Do not start modularization while a post-Play strict blocker is open.

PHASE GATES AND REQUIRED DELIVERABLES

Phase 0 — Baseline and reproducibility:

- Record HEAD, branch, `git status --short`, build result, focused test result,
  host GPU/capability summary, logging mode, resolution, and shader-cache state.
- Confirm no permissive/stub/trap-skip environment variable is active.
- Reproduce the loading frontier twice so a one-off race is not mistaken for a
  stable contract.
- Save all raw output beneath ignored scratch. The tracked report contains only
  sanitized facts, durations, counts, and source locations.

Phase 1 — Resolve the synchronization frontier:

- Map `ThreadFlag` creation to the guest call site and owning subsystem.
- Map every possible producer path to its HLE export, worker entry point,
  queue/command input, and expected `SetEventFlag` or equivalent completion.
- Capture thread start/exit and the last successful contract on the producer
  thread. The first earlier failure on that thread supersedes the wait timeout.
- Add a deterministic test for the evidenced missing contract before changing
  implementation. A generic EventFlag test alone is insufficient if EventFlag
  itself is behaving correctly and the producer never runs.
- Implement one semantic change and prove the signal now originates from the
  real producer. Record the next strict frontier.

Phase 2 — Reach and prove gameplay:

- Advance one strict blocker at a time through loading and scene creation.
- Use real keyboard/controller press and release edges for acceptance.
- Demonstrate a controllable character, movement in both directions, and at
  least one jump/attack/interact action while frames continue presenting.
- Inspect the scene for correct geometry, colors, texture interpretation,
  viewport/scissor behavior, and stable frame progression.
- Run with Vulkan validation where supported and record zero relevant errors,
  no device loss, no render-thread timeout, and no stuck GPU label.
- Measure performance only with silent function logging, fixed resolution, and
  recorded cache state. Do not make a target FPS claim from console logging.

Phase 3 — Freeze the working frontier:

- Add characterization tests for every compatibility seam required to reach
  gameplay, using sanitized packets/descriptors/ABI arguments only.
- Create a sanitized frontier report containing commit, commands, test counts,
  input sequence, frame/flip evidence, validation result, and performance
  conditions. Do not include the private fixture identity.
- Establish a baseline commit before any architectural extraction. If the
  strict scenario cannot be reproduced from that commit, the freeze is invalid.

Phase 4 — Architecture inventory:

- Measure files and functions, but classify them by responsibility, mutable
  state, ownership, threading, callers, dependencies, and existing tests.
- Current size signals include `ShaderSpirv.cpp` (~8,290 lines),
  `GraphicsRender.cpp` (~5,725), `GraphicsRun.cpp` (~4,521),
  `ShaderParse.cpp` (~3,473), `Shader.cpp` (~3,186), `Pthread.cpp` (~2,807),
  `Graphics.cpp` (~2,740), `Audio.cpp` (~2,716), `Window.cpp` (~2,539), and
  `GpuMemory.cpp` (~2,515). Recount before planning; these numbers are a
  snapshot, not acceptance thresholds.
- Produce an extraction table for each candidate: responsibility to move,
  proposed typed interface, inputs/outputs, owner, thread contract, error
  contract, mutable globals removed or retained, dependency direction,
  characterization tests, and strict-runtime verification command.
- Reject any boundary that cannot be described without generic `Utils`,
  `Common`, `Manager`, forwarding aliases, or bidirectional dependencies.

Phase 5 — Incremental modularization:

- Extract one cohesive responsibility per commit. Do not combine behavior
  changes with file movement or rename campaigns.
- Add characterization coverage first, move the implementation second, delete
  the old implementation in the same change, then rebuild and re-run gameplay.
- Preserve public behavior and one source of truth. Direct and indirect PM4
  paths must still share decoders; all surface consumers must still share one
  layout model; renderer policy must still depend on explicit capabilities.
- Revert an extraction if build, focused tests, menu, loading time, gameplay,
  input, frame output, validation state, or performance materially regresses.
- Update module documentation after each accepted extraction: purpose, public
  interface, invariants, ownership, thread safety, dependency direction, error
  behavior, and tests. Comments must explain contracts, not restate code.

NON-NEGOTIABLE RULES

- Read this entire AGENTS.md before editing. Do not weaken its invariants.
- Reproduce before editing. Capture the first strict error, packet/register
  values, submit ID, command offset, guest call path, and relevant state.
- Never invent a NID, ABI, structure layout, register meaning, tile mode,
  pitch, alignment, return code, or synchronization result. Triangulate from
  guest evidence, local call sites, upstream references, and a test.
- Never use `KYTY_BRINGUP_MODE=unsafe`, trap skipping, default success, assumed
  RGBA8/linear layout, fabricated resources, or placeholder shaders in
  acceptance runs. Unsafe bring-up is discovery-only diagnostics.
- One behavior has one implementation. Direct and indirect PM4 paths share a
  decoder; all resource consumers share one descriptor-to-layout calculation.
- An unsupported behavior must fail structurally and informatively. Do not
  hide it behind a generic fallback, compatibility alias, vendor check, or
  duplicated legacy path.
- Guest semantics remain platform-neutral. macOS, Linux, Windows, Vulkan
  extension, and GPU-vendor details belong at explicit host seams.
- AMD, Intel, NVIDIA, and Apple are capability inputs, never correctness
  policy switches. Select strategies from features, limits, formats, queues,
  and tested semantic alternatives.
- Do not add private fixture paths, keys, binaries, saves, assets,
  screenshots, crash dumps, or raw logs to Git. Keep them under an ignored
  local directory and refer to them only as `$KYTY_GUEST_ROOT`.
- Do not use a commit message that identifies the private workload. Describe
  emulator behavior, for example `fix(graphics): validate Gen5 barrier range`.
- Preserve existing working behavior. If an experiment regresses menu reach,
  pixels, input, flips, or build, remove/revert the experiment before trying
  the next hypothesis.

REPRODUCTION AND VERIFICATION COMMANDS

```bash
cmake -S source -B _build_linux -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C _build_linux
```

Configure and build on macOS:

Line count is a signal, not the goal. Do not split an atomic eight-line
function. Do split a long function that mixes parsing, state mutation,
allocation, Vulkan calls, and logging. Each extracted function/module must have
one purpose, explicit inputs/outputs, ownership, thread contract, error
contract, and a focused test. Delete the superseded implementation in the same
change; do not leave permanent forwarding aliases or duplicate semantics.

REFERENCE MATERIAL

Reference material may supply behavioral facts, algorithms, architecture
patterns, and test ideas. Every imported claim must be verified with a local
capture or a focused test before it affects Kyty behavior. Do not copy code,
private assets, proprietary SDK material, firmware, keys, or decrypted content.

For each confirmed fact, record the behavior learned and the local evidence
that proves it, without naming the reference project. Reimplement confirmed
behavior using Kyty's own types, boundaries, and diagnostics.

HANDOFF REPORT TEMPLATE

End every auxiliary-agent session with:

- Commit/base revision (no private fixture names).
- Build and focused-test commands plus pass/fail output.
- Strict command and first failure or verified gameplay checkpoint.
- Evidence table: verified fact, source, local reproduction, confidence.
- Files changed and why each belongs to the seam.
- Regression checks and performance measurement conditions.
- Exact next blocker and one proposed falsifiable hypothesis.
- Explicit statement that no diagnostic flag was required for acceptance.
- Phase and gate status: baseline, synchronization, gameplay, freeze,
  inventory, or extraction.
- If gameplay is not reached, the exact producer-side first failure and one
  falsifiable next hypothesis; never report the loading screen as success.
- If modularization began, the frozen gameplay commit and before/after evidence
  proving the extraction was behavior-neutral.

If a required fact cannot be evidenced, stop at a structured unsupported error,
report the blocker, and do not paper over it with a fallback or broad refactor.
```

Windows supports the generators and toolchains defined by the CMake files and CI.
Do not invent a Windows command from a Linux or macOS layout; inspect the active
workflow and generator first.

Build only the main script runtime when a full build is unnecessary:

```bash
ninja -C <build-dir> fc_script
```

Run focused tests through `fc_script`:

```bash
<build-dir>/fc_script '{kyty_run_tests()}' \
  --gtest_filter='SuiteName.TestName'
```

Confirm that a new or renamed filter actually selects the intended tests:

```bash
<build-dir>/fc_script --gtest_list_tests '{kyty_run_tests()}'
```

Run an authorized private fixture only when the task requires runtime validation
and `KYTY_GUEST_ROOT` is already available:

```bash
<build-dir>/fc_script scripts/run_guest.lua "$KYTY_GUEST_ROOT"
```

The strict run sets no `KYTY_BRINGUP_*` variables (and no removed legacy flags).
Capture the first error completely, including packet/register values and the
guest/host call path when available.

### 3. Form one hypothesis

State the suspected root cause and the evidence supporting it. Change one
variable at a time. If a hypothesis fails, remove the experiment before testing
the next one.

### 4. Work test-first

For every behavior change:

1. Add the smallest deterministic failing test.
2. Run it and confirm the expected failure.
3. Implement only the behavior required by the test.
4. Run the focused test until it passes.
5. Build and re-run the strict integration scenario.

Sanitized PM4 packets and surface descriptors are acceptable fixtures. Guest
code and assets are not.

### 5. Verify the real outcome

For graphics changes, a successful build and non-black pixels are insufficient.
Verify geometry, colors, resource interpretation, completed flips, absence of
Vulkan errors, and a recognizable correctly proportioned frame. Preserve local
visual evidence outside Git.

### 6. Refactor only behind a frozen frontier

After strict menu and gameplay acceptance exists, inventory oversized modules
with line counts, responsibilities, dependency direction, mutable globals, and
test coverage. Select one cohesive extraction at a time. For each extraction:

1. Record the pre-refactor strict frontier and focused test results.
2. Add missing characterization tests without changing behavior.
3. Move one responsibility behind a narrow interface.
4. Remove the original implementation rather than leaving an alias.
5. Build, run focused tests, and reproduce the strict frontier.
6. Revert the extraction if the frontier, frame, input, or validation state
   regresses.

## HLE and ABI rules

- Every export needs an evidenced name, NID, signature, calling convention,
  argument validation, return code, and side effect.
- Prefer guest error returns for expected invalid input. Assertions and process
  exits are for violated emulator invariants, not ordinary guest errors.
- Do not map a new NID to a convenient existing function until their contracts
  have been compared, including failure behavior.
- Keep registration centralized in the owning `Lib*.cpp` module.
- A generic missing-symbol stub may be used to discover which import is called;
  it must never be required by acceptance runs or releases.

## Graphics rules

### PM4 and normalized state

- Packet envelope validation belongs to packet parsing.
- Register bit decoding belongs to one state-decoder function.
- Direct and indirect packet handlers call the same decoder.
- Unknown registers report packet type, register, value, submit ID, and command
  offset, then stop in strict mode.
- Never label an unknown register harmless without proving its semantics and
  showing that the workload does not depend on it.

### Surface layout

- Format, block geometry, pitch, mip levels, depth/array layers, sample count,
  tile mode, metadata, size, and alignment form one descriptor-to-layout
  calculation.
- Compressed formats use block dimensions; bytes-per-pixel arithmetic is not a
  substitute.
- CPU upload/detiling, overlap tracking, Vulkan allocation, and writeback consume
  the same layout.
- An unknown descriptor returns a structured unsupported error. It does not
  assume four-byte texels or linear memory.

### Vulkan and GPU portability

- Collect device capabilities once and pass them explicitly to consumers.
- Classify each capability as required, optional with a semantically equivalent
  tested strategy, or diagnostic-only.
- A correct alternative for an absent extension is not a behavioral fallback:
  it must preserve guest-visible semantics and have tests for both strategies.
- Do not add AMD-, Intel-, NVIDIA-, Apple-, MoltenVK-, or driver-specific paths
  to guest state decoding or surface layout.
- Keep Vulkan validation clean when the platform supports the required layers.

## Platform portability rules

- macOS is a distinct supported host, not a Linux build label.
- Use portable C++ and existing Core/Sys abstractions in shared code.
- Confine `__APPLE__`, `_WIN32`, and Linux-specific branches to platform-facing
  implementation files.
- Do not use Apple frameworks, Win32 APIs, or Linux syscalls in HLE, PM4,
  shaders, surface layout, or renderer policy.
- Treat host CPU architecture separately from host OS. Preserve the current
  native x86-64 path while keeping future execution backends possible.

## Diagnostic flags

Default runtime mode is **strict**: `EXIT_NOT_IMPLEMENTED` aborts with stack and
subsystem shutdown; missing imports do not receive stubs; unknown indirect GPU
registers are fatal. Strict acceptance runs must not set any `KYTY_BRINGUP_*`
variable (`scripts/run_guest.lua` rejects them unless
`KYTY_BRINGUP_ALLOW_DIAGNOSTIC=1` is set for an authorized smoke only).

### Centralized unsafe bring-up (`Kyty::Core::BringUp`)

Diagnostic continuation is centralized. Do **not** invent per-game exceptions
or cite unsafe survival as compatibility. Neighbor PRX soft-preload is
**unsafe-only** (`prx_preload` feature); strict acceptance never auto-preloads.

| Variable | Meaning |
| --- | --- |
| `KYTY_BRINGUP_MODE=unsafe` | Enable diagnostic policy (absent ⇒ strict). |
| `KYTY_BRINGUP_FEATURES` | CSV: `not_implemented`, `missing_function_import`, `gfx_permissive`, `prx_preload`. Absent under unsafe enables the first three only; **`prx_preload` is always explicit**. |
| `KYTY_BRINGUP_SUBSYSTEMS` | CSV scopes: `core,loader,kernel,graphics,audio,network,hle,other`. Absent ⇒ all. |
| `KYTY_BRINGUP_BURST_LIMIT` | Max hits per site inside the window (default 10000). |
| `KYTY_BRINGUP_BURST_WINDOW_MS` | Window length in ms (default 1000). |

Unknown, empty, zero, or contradictory values abort at process start
(`BringUp::InitFromEnvironment` from Core subsystem init; no silent strict
fallback after a parse error). Circuit-break on a site re-enters the normal
strict abort after printing a summary. Repeated `EXIT_NOT_IMPLEMENTED` continues
log once per site (no full stack spam on every hit). The policy never
fabricates EventFlags, fences, memory, or sync results. Only **Func** imports
may receive missing stubs (with a minimal return-class taxonomy); Object / TLS /
NoType stay strict `EXIT`. Neighbor PRX scan is **not** part of default unsafe
features — set `prx_preload` explicitly.

**Removed (intentional break):** `KYTY_STUB_MISSING` and `KYTY_GFX_PERMISSIVE`.
Using them is a configuration error.

Other diagnostics (unchanged, still not acceptance modes):

- `KYTY_FAULT_LOG=1`: signal-safe fault diagnostics.
- `KYTY_CRASH_REPORT=/absolute/path.json`: writes the bounded fatal-fault JSON
  report. `KYTY_CAPTURE_DIR` supplies `crash-context.json` by default when an
  explicit report path is absent.
- `KYTY_CRASH_MEMORY=1`: on supported POSIX hosts, adds at most 24 fault-safe
  64-byte windows around plausible guest-data pointers found on the captured
  stack. It is disabled by default and its output may contain guest data; keep
  the report in untracked scratch.
- `KYTY_TRACE_LIBC=1`: targeted single-step tracing.
- `KYTY_SKIP_UD2=1`: skips a guest trap for diagnostics; invalidates normal
  execution. **Not** part of the bring-up policy.
- `KYTY_PIPELINE_FAIL_DUMP=<directory>` and `KYTY_TRANSPORT_DUMP=<directory>`:
  opt-in local evidence dumps (SPIR-V of a failed pipeline; the guest program
  that needs fragment wave transport). The directory must already exist and is
  never created. File names are fixed components, created exclusively (an
  existing file, symlink or FIFO is not overwritten), each file is capped at
  16 MiB and the process at 64 MiB, and a cut dump is reported as truncated.
  Each file's status is reported in the fatal transport message or the debug
  log; a rejected dump never changes the outcome of the run. Keep the directory
  in untracked scratch.

Agent diagnostics JSON protocol version is **5** and includes `bringup.mode`,
features, subsystems, limits, unique sites, continuations, missing-import
metrics, and last circuit-break (`BringUp::WriteDiagnosticsJson`).

No diagnostic flag is enabled by default or cited as proof of compatibility.

Integration matrix (process-isolated):

```bash
cmake -S source -B _build_linux -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C _build_linux fc_script kyty_bringup_integration
ctest --test-dir _build_linux --output-on-failure -R KytyBringUpIntegration
```

## External references and licensing

Reference implementations may supply names, concepts, algorithms, architecture
patterns, and test ideas. Kyty is MIT-licensed; do not copy their code into this
repository. Record the behavioral fact and its local evidence, without naming
the reference, then implement it against Kyty's own types.

Use PS5-focused references for guest ABI and AGC evidence, mature emulators for
renderer/capability architecture, and official Vulkan documentation for host API
semantics. Do not assume another console's GPU behavior applies to PS5.

## Code quality

- Follow `source/.clang-format` and the existing C++17 style.
- Prefer focused functions and explicit types over duplicated bit manipulation.
- Keep headers minimal and ownership clear.
- Avoid broad renames, compatibility aliases, dead code, commented-out paths,
  magic constants without provenance, and unrelated cleanup.
- Comments explain evidence, invariants, and non-obvious hardware semantics; they
  do not narrate obvious code or advertise another project.
- Treat warnings, `git diff --check`, and new validation messages as failures to
  investigate.

## Completion checklist

Before committing a behavior change:

1. The focused test failed before implementation and passes afterward.
2. `ninja -C _build_macos` succeeds.
3. `git diff --check` succeeds.
4. The strict local scenario advances or renders more correctly.
5. No missing-symbol stub or permissive register skip is needed for the claimed
   behavior.
6. No tracked file contains fixture information or generated evidence.
7. No OS or GPU vendor was made a hidden correctness requirement.
8. Existing working behavior was rechecked.
9. The commit message describes emulator behavior without identifying a private
   compatibility fixture.
10. Any refactor preserves the frozen strict frontier and leaves one active
    implementation of each behavior.
11. New or extracted modules have a documented responsibility, ownership model,
    dependency direction, and focused tests.
