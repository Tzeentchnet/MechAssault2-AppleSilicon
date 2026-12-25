# Apple Silicon roadmap: 30 FPS+ in menus and missions

Goal: native arm64 build that holds **≥ 30 FPS in the front-end menus and in
active campaign missions**, with no CPU fallback in steady state.

Where we are (2026-12-24, on `main`, with upstream 1.2.7 merged):

- The bar is met at 1920×1080 on an M5, with nothing drawn by the CPU: title
  menu 138 FPS (median), Main Hub 267 FPS, and first mission 198 FPS (cold)
  and 206 FPS (warm) over 180 s of active play with no frame over 20 ms. The
  mission figures are one run each on 1.2.7. The menu and hub were measured on
  1.1.5. Phase 7 has the runs.
- Still open: rare long frames (Phase 6), 0.2–0.5 s freezes while a scene
  loads (Phase 7), sound checked by ear, misplaced button prompts, and
  everything after the first mission.
- [renderer.md](docs/apple-silicon/renderer.md) describes the renderer as it is
  now. The [issue register](docs/apple-silicon/issues.md) lists what is known to
  be broken.

How it got here, measured at 640×480 on 2026-12-12 and 2026-12-13:

- `nv2a_metal.mm` is a GPU-resident Metal renderer. It has exact visibility
  counts, cube maps, stencil (`Depth32Float_Stencil8`) and fog factors that
  match the CPU path.
- Menu (title screen, idle, 60 s, `perf_probe.sh`):

  | Step | Median FPS | GPU waits / 60 s | Declined draws |
  |---|---|---|---|
  | Resident renderer (earlier session) | ~9.4 | n/a | G8B8 surfaces |
  | + G8B8 render targets | 7.3* | 8,186 | 1,364 (border colour) |
  | + any texture border colour | 10.0 | 11,852 | 0 |
  | + GPU render-to-texture (colour) | 12.0 | 1,600 | 0 |
  | + GPU depth-as-texture | 12.9 | 833 (≈1/frame) | 0 |
  | + GPU vertex programs | 52.4 | 3,534 (≈1/frame) | **0** |
  | + GPU attribute fetch | 54.9 | 3,715 (≈1/frame) | **0** |
  | + async reports, GPU presentation | 132.9 | 16 (dumps); frame cap 9,212 | **0** |
  | + hardware depth (no shader depth write) | 166.5 | frame cap only | **0** |
  | + specialised combiner shaders | **462** | frame cap only | **0** |

  \*Different screen from the earlier ~9.4: keypresses were not delivered.
- The menu has no fallbacks, no mid-frame GPU waits and no CPU vertex
  programs: all 30 title programs compile to MSL in about 0.5 s in total,
  and only the ~100 draws issued during those compiles use the CPU
  interpreter. Vertex programs alone took it from 12.7 to 52.4 FPS (A/B with
  `RECOMP_METAL_VERTEX_PROGRAMS=0`, same build). The pushbuffer thread now
  mostly waits. GPU attribute fetch then cut its draw time from 3.7 to
  2.0 ms per frame (A/B with `RECOMP_VERTEX_PULL=0`: 51.3 → 54.9 FPS). The
  busiest CPU work left at that point was the audio DSP emulator (`dsp56k_*`).
  Upstream 1.2.7 can replace it with native code (see
  [runtime.md](docs/apple-silicon/runtime.md#audio-input-and-presentation)).
- `RECOMP_PERF=1` logs `[PERF]`, `[PERF-VISIBILITY]` and `[NV2A-METAL]` lines:
  accepted and declined draws, declines grouped by reason, render-to-texture
  blits and reuses, sampled declines, and textures that force a write-back.
- First mission (`perf_probe.sh --mission`, 60 s from player control; the
  player stands at the mortar tutorial prompt):

  | Step | Median FPS | GPU waits / frame | Declined draws / frame |
  |---|---|---|---|
  | GPU attribute fetch (menu state of the art) | 9.5 | ~11 | ~73 (surface 47, texture_format 24, primitive 2) |
  | + anisotropic textures on the GPU | 12.3 | ~9 | ~51 (surface 44, 3D texture 6) |
  | + swizzled render targets resident | 23.5 | ~7.6 | ~6.7 (3D texture 5.9, line strip 0.8) |
  | + 3D (volume) textures on the GPU | 39.7 | ~5.2 | ~1.4 (line strip) |
  | + lines on the GPU | 46.5 | ~3.0 | **0** |
  | + aliased write-backs deferred on the GPU | 96.9 | ~1 (visibility) | **0** |
  | + async reports, GPU presentation | 125.6 | 0 (+ frame cap ~0.7) | **0** |
  | + hardware depth (no shader depth write) | 129.4† | 0 (+ frame cap ~0.25) | **0** |
  | + specialised combiner shaders | **192.5** | 0 (+ frame cap ~0.05) | **0** |

  †A busier stretch than the rows above: 707 draws a frame against 408 in
  the 121 FPS run before it. GPU time 8.1-8.3 -> 6.0 ms a frame.

  `RECOMP_PERF` now logs waits by reason (`waits: visibility=… alias=…`).
  Before the deferral, the mission's waits were 63% visibility (one
  `GET_REPORT` a frame, with ~700 counted batches: nearly the whole scene
  is one test) and 37% alias evictions. The game renders a 320x240
  (pitch 1280) and a 160x120 (pitch 640) surface over the same memory at
  `0x80053000` every frame, and each switch cost a wait, a CPU write-back and a
  reload. The one wait left per frame was `GET_REPORT`; present
  piggybacked on it (its write-back found the GPU idle).
- Nothing waits once a frame now (2026-12-12). `GET_REPORT` is written by a
  command buffer's completion handler, and present hands the scanout to the
  window's `CAMetalLayer` without a write-back. The waits left are the
  frames-in-flight cap (`waits: frames=…`): the CPU now runs more than two
  frames ahead of the GPU, so GPU time is the next thing to measure.
- The GPU is the limit (2026-12-13). The perf line now carries `flips=` and
  `gpu-busy=` (command buffer GPU time, overlaps counted once). First
  mission: 121.1 FPS median, 8.1 ms GPU per frame of an 8.26 ms frame, so
  the GPU is ~98% busy at 640x480; 3 command buffers, ~408 draws and ~38
  surface-copy blits a frame. CPU-side savings (triangle decomposition) no
  longer raise FPS; GPU cost per frame does, and it scales with resolution
  for 1920x1080.
  - Pass splits are not the cost. `passes=` counts encoders: the title menu
    has 25 render passes, 19 blit passes and 18 render-to-texture copies a
    frame (a busy mission stretch: 46, 48 and 37). An experiment that sampled
    the resident surface directly (coordinates rescaled to the padded
    texture) whenever it was not one of the draw's attachments halved the
    copies (18 -> 9), left 25 render passes and moved GPU time not at all
    (7.51 vs 7.52 ms a frame). Not kept: clamp addressing at the padded edge
    would also have needed shader work.
  - A Metal System Trace (`xcrun xctrace record --template 'Metal System
    Trace' --attach <pid> --time-limit 3s`, then `xctrace export` of the
    `metal-gpu-intervals` table) of the title menu on an M5: almost all GPU
    time is fragment work, one render pass alone ~2.1 ms a frame, and the
    compiler reports 272-byte register spills.
  - [x] **Hardware depth** (2026-12-13). Every depth-tested draw used a
    fragment function that rounded depth to the guest's integer step, which
    turns off early depth testing and hidden-surface removal on Apple GPUs.
    The hardware now writes the interpolated float depth (as xemu does).
    Title menu 7.54 -> 5.98 ms GPU a frame, 132 -> 166.5 FPS; first mission
    6.0 ms a frame, 129.4 FPS on a busier stretch, coplanar road markings
    still clean. `RECOMP_METAL_DEPTH=exact` restores the rounding (8.16 ms):
    the guest-exact tests run that way. What changes: a fragment compared
    with depth cleared or loaded from guest RAM can differ by under one
    integer step, so `EQUAL` against such a value, or `LEQUAL` within one
    step of it, may go the other way. Redrawn geometry still passes `EQUAL`.
  - [x] **Specialise the combiner fragment shader** (2026-12-13).
    `pixel_color` indexed its 16-register file with runtime values, so it
    lived in memory (the spills above), and branched on stage modes for
    every pixel. The words that steer it (combiner programs, stage modes,
    final combiner, texture kinds, border modes, alpha test, depth clip) are
    now function constants (`kControl`… in the shader, `FragmentSpec` here),
    with words a state cannot read zeroed so equivalent states share a
    variant. Each variant compiles in the background (function, then
    pipeline); until it is ready the draw uses the generic shader, which
    reads the same words from the Guest buffer. Every constant needs its own
    `is_function_constant_defined` test, and the generic function must also
    come from `newFunctionWithName:constantValues:` (with none set), or Metal
    rejects it. `RECOMP_METAL_SPECIALISE=0` turns it off, `=sync` compiles
    before the first draw (the tests run that way;
    `metal_backend_textures_generic` reruns the texture suite on the
    generic shader). Title menu: 5.88 -> 1.81 ms GPU a frame, 169.5 -> 462
    FPS, 51 variants. First mission: 192.5 FPS, 4.0 ms GPU a frame at 652
    draws, 605 variants compiled (36 s of background compile in total, none
    failed), 0.04% of draws on the generic shader. The pushbuffer thread
    (~4.2 ms of draw work a frame) is now the mission's limit.
  - [x] **Keep compiled variants across launches** (2026-12-14). The
    renderer keeps a list of every vertex program (as NV2A words) and
    fragment variant (`PipelineRecipe` + `FragmentSpec`) it has compiled in
    `~/Library/Caches/MechAssault2/metal-shaders.bin`
    (`ma2_metal_open_cache`). At launch, before the executor starts, all of
    them begin compiling in the background, so later draws find them ready.
    The file is saved at most every ten seconds while it changes, and at
    destroy. Until the clean quit (2026-12-24) quitting never reached destroy,
    so the regular saves were the only ones.
    The file is written whole and renamed into place. A changed combiner shader source, a bad checksum or
    a malformed record makes the renderer ignore the file and replace it.
    `RECOMP_METAL_CACHE=0` turns it off; `metal_backend_shader_cache` checks
    that a second renderer draws specialised at its first draw, and that a
    damaged file is replaced.
    First mission at 1080p: without the file, 1,084 generic draws and 626
    variants + 393 programs compiled on demand. With it: all 1,019
    compiled 62 ms after launch, 5 generic draws (states new to that run,
    then added), program compile time 145 -> 15 ms. Frame rate is
    unchanged (97.7 vs 99.5 FPS median, within run-to-run variation).
    *Why not `MTLBinaryArchive`:* Metal's per-app shader cache already
    keeps the compiled code (a warm launch compiles 626 variants in
    ~60 ms). An archive only helps on a first launch, if it ships with the
    app. We cannot ship one, since the shaders come from the user's disc.
    Apple's header advises against updating archives at runtime, and they
    go stale with OS updates just like the system cache. Archives do work
    with source-compiled libraries and specialised functions
    (`MTLPipelineOptionFailOnBinaryArchiveMiss` found all 40 test
    pipelines), so this stays an option.

Why declines matter: each declined draw falls back to the CPU rasterizer. That
needs a full GPU sync, a write-back to guest memory and a reload, so one
decline per frame can cost more than the rest of the frame.

---

## Phase 0: Measurement you can trust (do first; it gates everything else)

- [ ] **Clean profiling environment.** Before each run:
  - Check `top -o cpu` / Activity Monitor. Wait for Spotlight (`mds_stores`),
    `photoanalysisd`, `backupd` and similar to settle, or exclude the game,
    build and cache folders from Spotlight.
  - Use AC power and turn Low Power Mode off.
  - Record the start time. Abort and investigate if startup is far over the
    usual time; a slow start is a symptom in its own right, not noise.
  - Some launches stop at boot after one clear with
    `[DISC-ERROR] archive=D:\Templates.mgf` (2 of 5 on 2026-12-12; also in
    earlier sessions' logs). The probe then waits out `--startup-limit`
    (default 1200 s): pass `--startup-limit 120` and rerun. Not yet
    diagnosed.
  - One cold launch (2026-12-14, 1 of 3 that day with a fresh home)
    stopped flipping about 220 s in, during the opening sequence: the
    guest stayed alive with its kernel calls nearly idle, the pushbuffer
    had no work (`flips=0`), and no error was logged. `--mission` then
    reports no player control. Not yet diagnosed; rerun.
- [x] **Startup time.** Solved: the game draws **~7 s** after launch. The
  "17-minute startup" was the probe waiting for `runtime-private.log`, which is
  only written with `MA2_PRIVATE_DIAGNOSTICS=1`.
- [x] **Perf-probe script:** `tools/apple_silicon/perf_probe.sh` (no private
  paths). It runs an isolated HOME with `RECOMP_PERF=1`, waits for drawing,
  captures N seconds plus an optional `sample` profile, and prints FPS, the
  last Metal counters and decline samples.
  - [x] Input goes through `RECOMP_UI_LIVE` (in-process). `--mission` taps
    Return until `RECOMP_BOT_DIAG` reports the player's look component, then
    measures. The opening cinematic does not skip, so that takes about 152 s
    from launch. Until 73599c2 (2026-12-22) it took 274-290 s, because the
    taps kept pausing the scene. `--dump-every N` saves frames to check the
    scene.
  - [x] p50/p99 frame time: `[PERF-PACING]` reports each 5 s window's
    median, p95, p99 and max, and counts intervals over 36 ms and 50 ms.
    Percentiles do not add up across windows; those counts do, so the
    probe checks p99 ≤ 36 ms over a whole run as "at most 1% of intervals
    over 36 ms". `--active` plays during the measurement (walks forward
    and back, turns the camera, fires every 2 s; it stays near the fight,
    where a mission draws ~500 times a frame), and `summary.txt` ends with
    an acceptance
    verdict from the measurement's own log lines: unique FPS, intervals,
    declined draws and CPU presents, audio underruns (`[SDL2]` line under
    `RECOMP_AUDIO_STATS`, which the probe sets) and a running guest.
  - [x] `--round-trip N` (with `--mission`) then quits from the pause menu
    to the Main Hub, measures the hub idle for N s, re-enters the mission
    and measures N s more, each window with its own verdict. A transitions
    verdict covers the whole run: any pipeline build over 4 ms on the
    pushbuffer thread (a shader compile in the frame path) fails it, and
    each transition's intervals over 50 ms and texture misses over 4 ms
    are listed. The probe tells the scenes apart by look components: the
    title menu, the mission, the hub and the mission again each get a new
    one.
- [ ] **Fixed benchmark scenes.** Pick three and keep them:
  1. main menu idle,
  2. first mission, first 60 s after the HUD appears (`--mission`; done),
  3. a heavy combat or explosion moment.
- [ ] **Profiling recipe.** Run `sample $(pgrep -x mechassault2_recomp_guest)`
  for CPU, with the Metal System Trace in Instruments for GPU and command
  buffer timing. Record per-thread time for the guest CPU thread, the
  pushbuffer thread, raster workers and audio.
- [x] **Counters** for GPU waits (`finish()` calls), command buffers
  committed, bytes uploaded, texture-cache misses and pipeline builds. With
  `RECOMP_PERF=1` the `[NV2A-METAL] operations=` and `vertex programs:` lines
  give them as running totals; divide the change between two lines by the change
  in `flips=` for a per-frame figure.
  - [ ] They are averages, so they cannot explain one long frame (see the load
    stalls in Phase 7).

Exit: we can say what each frame's milliseconds are spent on, for the menu and
for a mission.

## Phase 1: Zero fallback in the menu

- [x] **G8B8 render targets (NV2A surface format `0xA`).** A resident BGRA8
  texture with only green and blue writable (R=0, A=1), packed to 16 bits on
  load and write-back, as in the D3D11 backend. Tested by `g8b8_tests`.
- [x] **Any texture border colour.** The menu samples its G8B8 target
  (`LIN_G8B8`, `0x17`) with border colour `0x80808080`, which Metal samplers
  cannot express. The sampler now uses a transparent-black border and the
  shader adds `border × (1 − filter coverage)`. This is exact for
  single-level, nearest or bilinear sampling, as the CPU path samples.
  Mipmapped or cube textures with custom borders still decline.
- [x] Menu re-run with `RECOMP_PERF=1`: **`declines: none`**.
- [x] Fixed the CPU fallback in `nv2a_pb_exec.c`, which packed G8B8 as R5G6B5.
  Tested by `backend_executor_g8b8_surface`.
- [x] **GPU render-to-texture.** A linear texture that is exactly a resident
  surface (`0x12`/`0x1E` from A8R8G8B8, `0x17` from G8B8, `0x12`/`0x1E` from
  Z24S8 depth) is copied on the GPU in command order. There is no write-back,
  no wait and no texel decode. Copies are reused while the source's version is
  unchanged. Tested by `render_to_texture_tests`.
- [ ] **Turn decline logging into a regression gate.** A bounded test route
  fails if any decline reason other than an allow-listed one appears.

Expected: the menu is no longer bound by fallbacks. What remains is
per-frame sync, uploads and vertex work (Phase 3).

## Phase 2: Mission coverage

- [x] Run the first mission and rank its declines (table above).
- [x] Anisotropic textures (CONTROL0 log2 anisotropy with linear filters)
  set the sampler's `maxAnisotropy`, as D3D11 does; only a custom border
  colour still declines.
- [x] Swizzled (type 2) A8R8G8B8 render targets are resident: Morton-order
  load and write-back with the CPU rasterizer's masks, and single-level
  `0x06`/`0x07` textures of the same address and extent are GPU copies.
  Depth with a swizzled colour target still declines.
- [x] **3D (volume) textures** (`fmt1a/64x64/lv7/dim3`, stage 0 PROJECT3D):
  swizzled or compressed volumes upload as Metal 3D textures with every
  level, bound at `texture(8 + stage)`, and the sampler honours W
  addressing. Volumes in other stage modes (the CPU samples them at w = 0),
  linear volumes and custom W borders still decline. First mission
  23.5 -> 39.7 FPS median.
- [x] **Lines** (prims 2-4): drawn as Metal line lists, as the D3D11
  backend draws them (a loop closes on its first vertex; culling never
  removes a line), from transformed vertices and from GPU vertex programs.
  The CPU rasterizer draws no lines, so each declined strip (`n=6`,
  alpha-blended, about 1.4 a frame) cost a sync for nothing. The first
  mission now has no declines: 39.7 -> 46.5 FPS median. Points still
  decline.
- [ ] Close declines in order of cost, if later missions hit them. Quads, quad
  strips and polygons are already drawn as triangles, P8 and YUV textures are
  decoded, and aliased surfaces no longer wait (Phase 5). What still declines:
  - polygon offset (`setDepthBias` could do it),
  - points,
  - R5G6B5 colour targets,
  - depth or stencil testing with a swizzled colour target,
  - linear volumes, volumes outside PROJECT3D, and custom borders on mipmapped,
    cube, volume or anisotropic textures.

  [renderer.md](docs/apple-silicon/renderer.md#what-still-falls-back-to-the-cpu)
  has the full list.
- [ ] Check emissive and lamp lines (the purple/yellow edges from `TODO.md`)
  against the CPU oracle once the scene is drawn fully on the GPU.

## Phase 3: GPU vertex work

- [x] **Run NV2A vertex programs on the GPU** through the
  `draw_program_indexed` hook. `nv2a_metal_vsh.cpp` translates each program
  to MSL, following `nv2a_vsh_interp.c` exactly (zero-guarded multiplies,
  `rcp(0)`, `log(0)`, the ILU-pairs-write-R1 rule). Compiles run in the
  background with safe math, and a batch stays on the CPU interpreter until
  its program is ready. The 192 constants go in with `setVertexBytes`.
  Programs that write constants (`CXT_WRITE`) and the flat legacy colour path
  stay on the CPU. `RECOMP_METAL_VERTEX_PROGRAMS=0` turns this off and `=sync`
  compiles before the first draw. `metal_backend_vertex_programs` compares
  every opcode family, and oD1/oFog in three fog modes, pixel for pixel
  against the interpreter.
  - [ ] Fixed-function transform and lighting (`xf_mode` without a program)
    still runs on the CPU, if MA2 uses it at all. Check in missions.
- [x] **Pass vertex attributes straight through** (the `draw_buffers` hook).
  Each batch copies the guest byte ranges its indices reach into the upload
  ring (nearby arrays share one copy) and the generated function decodes
  every type `fetch_attr` knows (D3DCOLOR, S1, F, UB, S32K, CMP) from them.
  Copies, not zero-copy views of guest RAM: the guest may rewrite an array
  once the executor moves on, before the GPU runs. Indices far apart
  (`fetch_sparse`) or ranges too large (`fetch_range`) fall back to the CPU
  fetch. `metal_backend_vertex_programs` checks every format, unaligned
  strides, defaults and immediate values pixel for pixel against the CPU
  fetch.
  - [x] **Cheaper draw bookkeeping on the pushbuffer thread** (2026-12-14).
    A 10 s `sample` of the first mission at 1080p showed the executor
    thread busy throughout, with ~20% of it in `stringWithFormat:` building
    each draw's pipeline key and ~10% decomposing primitives into a
    `std::vector` one `push_back` at a time. The key is now a `PipelineKey`
    struct (recipe + shaded) in a C++ hash map, and specialised variants
    match on it by bytes. Index lists go into a buffer the renderer reuses,
    with one pass for their range, which `plan_fetch` now takes instead of
    scanning again. Samplers and depth states moved from `NSDictionary`
    with `NSNumber` keys to C++ maps. Samples in the thread: pipeline
    lookup 711 -> 54, sampler 135 -> 4. First mission: 93.5 -> 125.5 FPS
    median, 0 declines; a third of frames now wait for a frame in flight,
    so the GPU shares the limit.
  - [ ] Left on the thread: texture contents are rehashed once a frame
    (~9% of it), as macOS has no guest write tracking yet (the Windows
    write watch in `nv2a_gpu_memory.c` is stubbed there); ~40
    render-to-texture copies a frame each switch encoders. `RECOMP_PERF`'s
    own timers cost ~13% (`clock_gettime(CLOCK_MONOTONIC)` is slow on
    macOS); normal play does not run them.
- [x] **Pipeline-state cache keyed by a compact state hash.** In memory,
  and on disk as a list of states that compiles at launch (Phase 3's
  shader cache; Metal's own cache keeps the code). recompose ships
  persistent SPIR-V and pipeline caches next to the executable for the
  same reason.
- [x] **No pipeline builds on the pushbuffer thread for new vertex
  programs** (2026-12-14). The 180 s active samples (Phase 7) showed every
  interval over 50 ms right after a *generic* pipeline was built for a new
  vertex program: `newRenderPipelineStateWithDescriptor:` linking the
  generic combiner against a new vertex function took 82-124 ms, on the
  thread, while the specialised variant compiled in the background anyway.
  That build now runs in the background too, and until it is ready the draw
  declines as `program_pending`, so the CPU transforms its vertices for the
  fixed vertex function (as while the program itself compiles; the GPU
  still rasterises). `pipeline-builds=` on the `vertex programs` line counts
  those draws. With `RECOMP_PERF`, `[NV2A-METAL] slow ...` lines name any
  synchronous pipeline build or texture-cache miss over 4 ms; afterwards
  only texture misses remained (up to ~19 ms for a 512×512 DXT with mips,
  decoded a texel at a time), and row decoding (Phase 4) brought those
  under 4 ms.

## Phase 4: Textures and uploads

- [x] GPU render-to-texture for swizzled `0x06`/`0x07` (Phase 2).
- [ ] `0x28` (SZ_G8B8) and sub-rectangles of a surface, if a scene uses
  them. Watch for `[NV2A-METAL] texture writeback` lines (none in the first
  mission).

- [x] **Faster texture-cache misses** (2026-12-14). A miss used to call the
  executor's texel callback once per texel. When the callback is the
  executor's own guest-memory decoder (`nv2a_pb_guest_texel()`), Metal now
  decodes whole rows with `nv2a_texture_decode_row`, as the D3D11 backend
  does. Swizzled rows step the Morton masks, and DXT rows decode each block
  row once. Every texel keeps its value: DXT rows now use the same
  arithmetic as the per-texel decode in the non-canonical expansion too, and
  `metal_backend_textures` compares rows against per-texel decoding over
  43 layouts. Swizzled volumes stay per texel. `RECOMP_METAL_TEXTURE_ROWS=0`
  turns it off.
  A/B on the same build, cold 180 s active samples at 1920×1080: per texel,
  47 of 894 misses took over 4 ms (worst 10.5 ms, all 512×512 DXT); with
  rows, none of 877 did. Both passed with a worst interval of 26.5 and
  27.9 ms, so misses were not the worst frame in either run.
  - [ ] Still possible: upload DXT1/3/5 straight as `BC1`/`BC2`/`BC3` (as
    D3D11 does; 4–8× less memory and no decode). Hardware BC decoding
    rounds differently from the CPU decoder (bit replication vs
    `v*255/31`), so the CPU fallback and the GPU would disagree by a level
    or so; weigh that before doing it.
  - Expand palettes and odd formats in a compute kernel, if a scene needs it.
- [ ] **Cheaper cache invalidation.** Hash on upload, track dirty pages for
  guest writes, and skip re-hashing large static textures every frame.
- [x] **Upload rings for vertices and indices.** Up to eight 16 MB blocks are
  used in turn, each again once the GPU has finished reading it (Phase 5).
  Constants go in with `setVertexBytes` and `setFragmentBytes`. Neither needs a
  `newBuffer` call per draw.
  - [ ] Surface loads, write-backs and readbacks still allocate a staging buffer
    each. Pool them if they show up in a profile.

## Phase 5: CPU and GPU overlap (frames in flight)

- [x] **Aliased surfaces without a wait.** An evicted 32-bit linear colour
  surface is written back on the GPU into an image of its guest bytes;
  guest RAM gets its dirty rows at the next `finish()`. A surface loaded
  over pending write-backs is assembled on the GPU from guest RAM plus
  those images. Texture decode, readback and present still wait. First
  mission 45.6 -> 96.9 FPS median (alias waits 10,766 -> 1 a run).
- [x] **Stop waiting on the GPU every frame.** Each command buffer has a
  serial and a completion handler that advances a watermark. The executor
  retires against it without waiting: upload blocks and visibility slots
  (reused a half at a time) are recycled, and deferred write-backs reach
  guest RAM. `finish()` remains for CPU reads of a GPU surface (readback,
  invalidate, dumps) and for rings that are full. Menu 54.9 -> 132.9 FPS,
  first mission 96.9 -> 125.6 FPS median.
- [x] **Bounded frames in flight (2).** `flip` submits the frame and waits
  only when the GPU is more than two frames behind (`waits: frames=…`).
- [x] **Resolve visibility queries asynchronously.** The optional
  `visibility_report` backend callback replaces `visibility_count`: the
  completion handler of the report's command buffer writes the timestamp, the
  count and then "done", as the GPU would. Reports to one address land in
  order. `RECOMP_METAL_VISIBILITY=sync` restores the wait.
- [x] **Host-owned presentation.** The optional `present` backend callback
  copies a resident A8R8G8B8 scanout into one of four present textures, and
  the main thread draws the newest into SDL's `CAMetalLayer` (letterboxed,
  nearest filtering, as SDL's logical size draws it). Guest RAM is not
  updated; readback still publishes the scanout on demand, so dumps work.
  Other scanouts (stale, R5G6B5, too small) fall back to the CPU presenter.
  `RECOMP_METAL_PRESENT=0` turns it off. The executor never blocks on vsync:
  only the main thread waits for a drawable.
  - [x] Check the window image against a dump in a real session (2026-12-13).
    Title menu, real window: three captures (`screencapture -l`) of the
    window's 4:3 area, scaled to 640x480, are each within 1.4-6 summed mean
    channel levels of a `RECOMP_FB_DUMP` frame; letterboxed, not flipped, same
    colours. 134.5 FPS median, `present=… gpu/0 cpu`, 3,403 of 7,334 frames
    shown (the rest superseded at 60 Hz).
  - [ ] Semaphores and notifiers are still released in pushbuffer order, not
    GPU order. That is safe while their inputs are copied, but a guest that
    waits on a fence and then reads a report or a surface could see older
    data than on hardware.
- [ ] **Frame pacing.** Check what the existing `RECOMP_VBLANK=paced` /
  `RECOMP_FLIP_PACING` do on macOS. Avoid a vsync wait inside the
  guest-visible device: the toolkit saw Burnout 2 drop "from about 136 frames
  a second to 27" from one such wait. Consider `CAMetalLayer.displaySyncEnabled`
  and a configurable `present.pacing = sleep | spin` (as in ssx3-recomp).

## Phase 6: CPU-side throughput

- [ ] **Thread placement on Apple Silicon.** Pin, or give QoS
  `USER_INTERACTIVE` to, the guest CPU thread and the pushbuffer thread so they
  stay on P-cores. Leave audio and raster workers to the scheduler. Check
  whether `RECOMP_GUEST_CPUS` / `pc_cpu_topo.c` understand P/E clusters.
  - [x] QoS (2026-12-22): both threads ask for `USER_INTERACTIVE`
    (`apple_frame_qos.c`); `RECOMP_FRAME_QOS=0` keeps host default
    scheduling. `[STALL]` reports of 37-54 ms frames showed both threads
    runnable with only 7-17 ms of CPU, so other work had the cores. Upstream
    1.2.7 merged, first mission, 180 s active, cold home, one run each:

    | Run | Unique FPS | Over 36 ms | Max | Underruns | Verdict |
    |---|---|---|---|---|---|
    | QoS | 197.6 | 0 | 19.9 ms | 0 | PASS |
    | Default QoS | 172.7 | 1 | 53.7 ms | 0 | FAIL (over 50 ms) |

    Two earlier default-QoS runs of the merge failed as well: 54.8 ms max,
    and 42.7 ms max with 1 underrun. The stalls are rare, so one QoS run
    supports the change but does not show they are gone.
  - [ ] More QoS samples and a 1.1.5 baseline. A warm one passed on
    2026-12-24 (Phase 7). The
    1.1.5 run of 2026-12-22 does not count: the game paused itself when its
    window lost focus (the probe now prevents that).
- [ ] **Raster worker pool** for whatever still falls back. Upstream reports
  "110 → 278 Mpx/s on four threads on an M4" with `RECOMP_RASTER_THREADS`.
  Confirm this build turns it on for macOS.
- [ ] **Pushbuffer executor hot spots.** Once the GPU work is gone, profile
  `nv2a_pb_exec.c` method dispatch. Check MMIO decode costs
  (`mmio_decode_a64.h`), lock contention, and per-method state hashing.
- [ ] **Audio cost.** Measure the APU/DSP thread in missions; it must not
  steal the P-core time the guest and pushbuffer threads need.
  - The first cold 180 s active sample with input (2026-12-14) had 39 audio
    underruns in bursts that match no frame hitch. The APU ran at 94% of
    real time in those 5 s windows: GP DSP 2.8 s of 5 s, the APU thread
    waiting 1.9 s on the DSP join, up to 44 voices in combat. Normally the
    producer runs ahead (queue full, constant backpressure), so an empty
    queue is a real stall. The SDL backend now counts underruns
    (`[SDL2] queued=... underruns=...` under `RECOMP_AUDIO_STATS`).
  - Cause found (2026-12-15): on macOS the APU and DSP threads ran at
    default QoS. The Windows path raises both to MMCSS Pro Audio, but
    `dsp_thread_set_prio` was a no-op off Windows, and `pc_cpu_topo` is not
    installed on the Apple build, so `plan=high` changed nothing. Every
    mission run since underruns were counted had 5–200 over the whole run,
    in bursts; menus and boots had none. The probe counts only the measured
    window, so a run failed whenever a burst fell inside it (2 of 3 180 s
    acceptance attempts on 2026-12-14; a 60 s linear-upscale run on
    2026-12-15). The GP work per frame is constant, yet in burst windows
    the APU thread's longest DSP join wait had a median of 14 ms (25–38 ms
    at worst) against ~2 ms in quiet ones: the DSP thread was not getting a
    core in time.
  - Fix (8b45c7d): `QOS_CLASS_USER_INTERACTIVE` for the APU thread and
    the DSP thread (`plan=high`; `plan=low` asks for default QoS),
    `RECOMP_APU_QOS=0` keeps host default scheduling. First mission, whole
    run (~340 s), same 60 s active settings:

    | Run | Underruns | Burst windows (5 s) | DSP join max (p90 / worst) |
    |---|---|---|---|
    | Default QoS, MetalFX | 77 | 7 of 66 | 14.4 / 35.4 ms |
    | Default QoS, linear | 98 | 13 of 66 | 25.1 / 38.2 ms |
    | QoS, run 1 | 5 | 2 of 67 | 9.7 / 11.5 ms |
    | QoS, run 2 | 0 | 0 of 67 | 10.2 / 13.3 ms |

    Both QoS runs passed with 0 underruns in the measured window.
    180 s acceptance samples (default window): with QoS, cold PASS (209 FPS
    median, max 18.5 ms, 0 underruns) and warm PASS (168 FPS, max 29.1 ms,
    0 underruns). One more cold run with QoS failed on two ~90 ms stalls of
    the whole process (max 91.0 ms), each with a 3-underrun burst while the
    DSP join wait stayed under 16 ms; not reproduced, cause unknown. A cold
    run with `RECOMP_APU_QOS=0` passed too (186 FPS, max 16.3 ms,
    0 underruns over the whole run), so QoS lowers the odds of bursts
    rather than being the only difference: bursts in 2 of 5 runs with QoS
    (5 and 6 underruns), 7 of 9 without (up to 200). Next: the same check
    for the guest and pushbuffer threads (Thread placement, above).
  - Stall diagnostics (b2872ea): a watcher thread polls per-thread CPU time
    and run state every 5 ms; when a flip is 50 ms overdue it writes a
    `[STALL]` report (process CPU, faults, page-ins, compression) and one
    `[STALL-T]` line per named `ma2.<role>` thread, with first and last
    stacks. The probe summary lists the reports; `RECOMP_STALL_WATCH=0`
    turns it off and a number of ms (10 or more) sets another limit. Until
    2026-12-22 it missed most stalls of 50-55 ms. Next: catch the ~90 ms stall again and read its report.
  - App Nap (a34acb9): while the window is open the host holds a
    user-initiated, latency-critical `NSProcessInfo` activity, so a hidden
    or background window no longer lets macOS coalesce timers and throttle
    every thread. `RECOMP_APP_NAP=1` keeps the host default. Not yet
    measured against the ~90 ms stall.
- [ ] **Compiler settings for the generated guest code:** `-O2`/`-O3`,
  `-mcpu=apple-m1`, and LTO for the runtime. Check that no debug or trace
  `getenv` checks run on hot paths. Cache env lookups once at startup.

## Phase 7: Acceptance (from `TODO.md`)

- [ ] Physical 1920×1080 with a correct 16:9 camera and HUD. Render scale
  1–4× (as BLiNX 2 offers) is a stretch option once 30 FPS holds at 1×.
  - Metal renders scene surfaces (linear, ≥ 640 wide) at
    `pc_display_render_extent`, like D3D11 (2026-12-13). Defaults are
    1920×1080, 16:9; `RECOMP_RENDER_WIDTH`/`RECOMP_RENDER_HEIGHT` change the
    size, and `RECOMP_PRESERVE_ASPECT=0` keeps the 4:3 view (1440×1080,
    pillarboxed). The guest sets `PC_ASPECT`, so the existing widescreen
    patches widen the projection and GUI anamorphically. Scaled surfaces live
    in private textures:
    - guest data is upscaled into them by compute;
    - colour goes back to guest RAM as a box average (the D3D11 rule);
    - depth and stencil go back as a centre sample.

    Visibility counts are divided by the pixel area. The presenter letterboxes
    by the frame texture's own aspect. `metal_backend_scaled` covers draws,
    edges, depth reload, visibility, aliases, render-to-texture, rescale and
    present.
  - Title menu at 1920×1080: 0 declines, 0 rescales, 138 FPS median,
    ~5.4 ms GPU a frame (1.8 ms at 640×480). Text in the 640×480 frame dumps
    is 0.75× as wide as in the 4:3 reference, which is the correct anamorphic
    squeeze.
  - First mission at 1920×1080 (2026-12-14): 0 declines, 0 rescales,
    94.2 FPS median (min 86.6), 7.3 ms GPU a frame at 808 draws a frame
    (4.0 ms at 640×480 over a lighter stretch). The frame dumps show the
    16:9 view squeezed into 640×480 as expected: the radar is 0.75× as wide
    as it is tall, and the HUD sits at the screen edges. A live window
    capture still needs Screen Recording permission.
- [ ] Cold-cache and warm-cache 180 s active-campaign samples:
  - average unique FPS ≥ 29.5,
  - p99 ≤ 36 ms,
  - no interval > 50 ms,
  - no stale frames, fallback, audio underrun, crash, hang or frozen
    simulation.

  Both pass at 1920×1080 in the first mission (2026-12-14), measured with
  `perf_probe.sh --mission --active --seconds 180` (cold: a fresh home, so
  no shader or game cache; warm: the cold run's home again):

  | Sample | Unique FPS | Over 36 ms | Max | Worst 5 s p99 | Draws/frame |
  |---|---|---|---|---|---|
  | cold | 181.5 | 0 | 35.7 ms | 10.3 ms | ~480 |
  | warm | 182.0 | 0 | 21.7 ms | 11.0 ms | ~490 |

  Neither had declined draws or clears, CPU presents, audio underruns or
  dropped blocks, and the player kept control throughout. Before the
  background pipeline builds (Phase 3) the cold sample failed with 4
  intervals over 50 ms (max 132 ms) and the warm one with 36 (max 411 ms).
  Not yet covered: audible audio (probes use SDL's dummy driver, which
  still plays in real time) and the audio stall seen once (Phase 6, Audio
  cost). Texture-cache misses now stay under 4 ms (Phase 4): the cold
  sample with row decoding (2026-12-14) passed at 260.2 unique FPS, max
  27.9 ms, worst 5 s p99 9.1 ms, with no slow work logged.

  With upstream 1.2.7 merged (2026-12-22) the cold sample passes with the
  game and pushbuffer threads at user-interactive QoS (Phase 6, Thread
  placement): 197.6 unique FPS, max 19.9 ms, worst 5 s p99 13.2 ms, 0
  underruns. The warm sample passed on 2026-12-24, with the clean quit in the
  build: 205.8 unique FPS, max 18.4 ms, worst 5 s p99 10.3 ms, 0 underruns and
  0 repeated frames. It ended with exit status 0.

  Frame contents are checked too (2026-12-14), without frame dumps or
  waits. With `RECOMP_PERF` (or `RECOMP_METAL_FINGERPRINT=1`; `=0` turns it
  off) each GPU present copy is followed by a compute pass that reads a
  128×72 grid of the frame into a buffer per present slot. The completion
  handler hashes it and counts a repeat when it matches the frame
  presented just before. `[NV2A-METAL] frame content:` lines give the
  totals and the longest run of repeats since the last line. With
  `--active` the verdict needs content FPS (flips less repeats) ≥ 29.5 and
  no frame repeated for over 50 ms; idle runs only report it, as a still
  menu may legitimately repeat. Static menu and loading screens before
  control repeated 32,724 frames, so the check sees real repeats. Active
  play at 1920×1080:

  | Sample | Frames | Repeats | Longest repeat | Content FPS | Max interval |
  |---|---|---|---|---|---|
  | cold | 43,311 | 0 | 0 ms | 239.5 | 18.2 ms |
  | warm | 40,781 | 1 | 3.9 ms | 225.4 | 17.1 ms |
- [x] The same 30 FPS bar in the menu, plus menu → mission → menu transitions
  without hitches from shader compiles (2026-12-14). `perf_probe.sh
  --mission --active --seconds 60 --round-trip 60` at 1920×1080 goes from
  the title menu into the first mission, quits to the Main Hub and
  re-enters the mission. Every window passes the bar, cold (a fresh home:
  no shader cache, no save) and warm (the cold run's home again):

  | Sample | Mission | Main Hub (idle) | Mission again | Max interval |
  |---|---|---|---|---|
  | cold | 194.9 FPS | 267.5 FPS | 224.2 FPS | 41.8 ms |
  | warm | 210.2 FPS | 267.6 FPS | 216.2 FPS | 17.1 ms |

  No window had declined draws, CPU presents, audio underruns or repeated
  frames over 5 ms. Neither run built a pipeline or missed a texture for
  over 4 ms on the pushbuffer thread at any point, launch and transitions
  included. The title menu itself was measured at 138 FPS (Phase 7 above).
  - [ ] Loads still stall the frame. Cold: up to 449 ms at boot, 206 ms
    loading the mission, 309 ms quitting to the hub, 202 ms re-entering.
    Warm: 193, 491 and 178 ms. Each falls on a scene load, with almost no
    texture misses around it, except the warm quit (97 misses in that
    report). Neither the 5 s counters nor a 10 s `sample` across that quit
    can split out one frame, so whether the renderer adds to these is not
    known yet. Next step if they matter: log the pushbuffer thread's busy
    time and texture misses for each interval over 50 ms. The bar covers
    play in a scene, so they do not fail it.
- [ ] Regression gates: CPU/Metal parity, input, movie skip, memory/MMIO,
  audio, privacy, and Windows.

## Stretch: 60 FPS and polish

- [ ] Uncapped or 60 FPS mode, only if game logic tolerates it. Several
  toolkit ports run at 60 (Gladius on Apple Silicon at 60 fps; TimeSplitters 2
  and BLiNX at 60 fps under recompose).
- [ ] User-selectable anisotropic filtering (the guest's own level is
  honoured since Phase 2) and FSR or other upscaling shader profiles, as in
  blinx2-recomp.
  - MetalFX spatial upscaling of the window draw (2026-12-15): when the
    1920×1080 frame goes into a larger letterboxed drawable,
    `MTLFXSpatialScaler` scales it before a 1:1 draw;
    `RECOMP_METAL_UPSCALE=metalfx|linear` (default metalfx). Downscale, equal
    size and the 640×480 path keep the linear stretch. Probes with a
    1600×900 pt window (3200×1800 drawable), 60 frames drawn a second in
    every run:

    | Run | FPS median | Window GPU a drawn frame | Frame waits |
    |---|---|---|---|
    | Title menu, MetalFX | 339 | 1.75 ms | – |
    | Title menu, linear | 362 | 0.34 ms | – |
    | First mission (active 60 s), MetalFX | 155 | 2.14 ms | 12,416 |
    | First mission (active 60 s), linear | 188 | 0.29 ms | 6,227 |

    MetalFX costs ~1.9 ms more GPU a drawn frame, about 11% of the GPU at
    60 Hz, twice the 0.95 ms a standalone benchmark gave at 3420×1924: here it
    shares the GPU with the scene. The two mission stretches were alike
    (~350 vs ~360 draws, 4.9 vs 4.7 ms scene GPU a frame), so the extra GPU
    work doubled the waits for frames in flight and cut the median FPS by
    about 18%, still ~5× the 30 FPS bar. Both runs had 0 declines, 0 CPU
    presents, 0 repeated frames and no interval over 36 ms. The MetalFX run
    passed; the linear run failed only on 4 audio underruns, from the
    audio threads' default macOS QoS (Phase 6, Audio cost), not the
    presenter. Two later MetalFX runs with the QoS fix: 146 FPS median at
    ~370 draws a frame, window 1.66–1.72 ms GPU a drawn frame, both PASS.
    One of them drew ~117 window frames a second instead of 60, and so did
    the later 180 s samples (~119), as if the display ran at 120 Hz; that
    doubles the scaler's work. Not explained yet.
    Left: compare the window image itself (needs a drawable readback or
    Screen Recording), and an optional 1280×720 render-scale profile for
    weaker Macs.
- [ ] An optional in-game FPS overlay key (Gladius uses F9 for FPS and F10 for
  the frame cap).

---

## What other Xbox recomp ports on Apple Silicon do

| Project | macOS rendering | Reported macOS perf | Takeaways for us |
|---|---|---|---|
| [sp00nznet/xboxrecomp](https://github.com/sp00nznet/xboxrecomp) (toolkit) | D3D8 HLE → OpenGL 3.3 on POSIX; NV2A pushbuffer executor + CPU rasterizer for static-XDK titles | Raster workers 110 → 278 Mpx/s (4 threads, M4) | Combiner shader cache, vertex programs decoded once per upload, 4 MB DrawPrimitiveUP ring, Morton unswizzle, `RECOMP_VBLANK=paced` |
| [Joshspeakman/recompose](https://github.com/Joshspeakman/recompose) | D3D8 HLE → Vulkan on MoltenVK | TimeSplitters 2 and BLiNX at 60 fps; TS2 frame 12.4 → 5.0 ms | Persistent SPIR-V and pipeline caches, 3 frames in flight with upload rings, guest lock released while waiting for present, IMMEDIATE present mode. D24S8 is missing on Metal (use D32S8). Metal always restarts strips at 0xFFFF |
| [elpetese/black-macos-recomp](https://github.com/elpetese/black-macos-recomp) | xemu's NV2A renderer, GL ES via ANGLE on Metal | ~30 fps in level 1 (ANGLE) vs ~15 fps on desktop GL | The closest match to our NV2A-level approach. Metal beat Apple's deprecated GL by 2× with no other changes. xemu's GPU vertex-shader and surface-cache design can be borrowed |
| [phobos665/gladius-recomp](https://github.com/phobos665/gladius-recomp) | D3D8 HLE (DirectXbox-Recomp) | 60 fps with sound, boot → first battle | HLE removes the pushbuffer cost entirely; worth it only for titles that keep D3D in a separate library |
| [apexJCL/ssx3-recomp](https://github.com/apexJCL/ssx3-recomp) | Metal (fork-specific) | Title → race tested; no FPS figure | `present.pacing = sleep/spin` setting |
| [apexJCL/blinx2-recomp](https://github.com/apexJCL/blinx2-recomp) | Metal | 30 fps (native rate), render scale 1–4× | Render scale, anisotropic filtering, scaling and shader profiles as user options |

Lessons:

1. Every Apple Silicon port at ≥ 30 FPS draws on the GPU with **no per-frame
   CPU fallback or readback**. Black only reached 30 fps once its GL path went
   through Metal.
2. The biggest gains elsewhere came from **frame pacing and present/lock
   handling, caches and upload rings**, not from the graphics API.
   recompose's 12.4 → 5.0 ms came from that kind of fix. Phases 4–5 matter as
   much as Phase 3.
3. **Persistent shader and pipeline caches** are standard. Without them, the
   first visit to each scene hitches.
4. For MA2, D3D is linked statically, so there is no D3D API boundary to
   replace (HLE). We stay at the NV2A level, which is xemu's model. Black is
   the closest reference point, at ~30 fps at 1920×1440 through Metal.
