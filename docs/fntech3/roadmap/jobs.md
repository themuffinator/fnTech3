# Engine multithreading and jobs

Part of the [fnTech3 roadmap](../ROADMAP.md). All eleven tasks (`JOB-01` through
`JOB-11`) closed on 2 January 2027 on Windows x86 with
[JOB-01..JOB-04 evidence](../2027-01-02-jobs-01-04-evidence.md)
(`4db10f6f`..`65cae1b8`) and
[JOB-05..JOB-11 qualification](../2027-01-02-jobs-05-11-qualification.md)
(`d7a3c5fb`..`3c92fbb8`). Shipping defaults remain `0` (`com_jobWorkers 0`,
`r_jobResample 0`, `r_jobSortDrawSurfs 0`, `s_jobAudioTraces 0`,
`sv_jobVisibility 0`, `cl_jobCapture 0`, `cl_jobCaptureRowParallel 0`, and
`com_profile 0`). Linux CI/sanitizer runs, low-core hosts and the remaining
unexercised retail profiles stay explicitly recorded as untested scope.

**Start with one engine-owned pool and one measurable workload.** Time the
serial engine, extract the common texture resampler, then split a large
image into horizontal bands. Compare every output byte and the time to
play. This exercises both renderer modules, the job interface and restart
safety without first changing the filesystem, GPU submission or simulation.

After that, prioritize the longest measured wait on the path to a playable
map, a presented frame or a sent snapshot. Large groups of independent
assets are the next loading target. For live play, try one view's draw
sort, world-only sound queries and per-client visibility in separate
experiments. Keep the serial implementation wherever parallel work loses.

- [What runs where today](#what-runs-where-today)
- [Scheduler design](#scheduler-design)
- [Lifetime and failure rules](#lifetime-and-failure-rules)
- [Checkpoints](#job-completion-checkpoints) and [implementation steps](#job-task-evidence-and-acceptance)
- [Benchmark and rollout rules](#benchmark-and-rollout-rules)

## What runs where today

Source review on 2 January 2027 at `ab81cc79`. These observations identify
ownership and potential hazards. They say nothing about which stage costs
the most on a particular machine.

| Path | Observed behavior | Boundary to preserve |
| --- | --- | --- |
| [Common frame](../../../code/qcommon/common.c) | `Com_Frame` services queued packets while waiting, handles events and commands, pumps services, then runs `SV_Frame`. A local client gets a second event and command pass before `CL_Frame`. Packets flush at the end. | Keep both passes, including Alice's wait accounting, input sampling, the loopback handoff, service pumps and flush on the engine thread. Never run server and client frames concurrently. |
| [Simulation](../../../code/server/sv_main.cpp) and [snapshots](../../../code/server/sv_snapshot.cpp) | Bots and `GAME_RUN_FRAME` run before outgoing messages. Visibility uses shared `sv.snapshotCounter`, per-entity stamps, portal walks and a snapshot history ring. | Keep ticks, bot decisions, game callbacks, RNG consumption, save/load, delta history and sends in their existing order. Copy data before any parallel filter. |
| [Client](../../../code/client/cl_main.cpp) | The normal frame sends commands, sets cgame time, updates the screen and then sound. Renderer simulation brackets the local server step. | Keep retail DLLs, QVMs, traps, prediction, UI, platform input, cvars and commands on the engine thread. No borrowed VM pointers may escape a call. |
| GLx and Vulkan | Both [GLx](../../../code/renderer/tr_cmds.c) and [Vulkan](../../../code/renderervk/tr_cmds.c) issue backend commands directly. [World traversal](../../../code/renderer/tr_world.c) writes surface view stamps. Vulkan distinguishes a partial flush from a finished frame. | Keep the GL context, global renderer state, command buffers, descriptor and resource management, queue submission, readback and presentation with their current owner. CPU jobs finish before their view or upload is consumed. |
| [Collision](../../../code/qcommon/cm_trace.c) and [sound](../../../code/client/audio/openal/AudioSystemShared.inl) | Traces update brush, patch and terrain stamps, `cm.checkcount` and last-hit state. OpenAL environment and occlusion queries use collision. | An ordinary `CM_BoxTrace` is unsafe on a worker, even with a const input ray. Preserve the simulation's last-hit result and the sound update's ordering. |
| [Files](../../../code/qcommon/files.c) and [memory](../../../code/qcommon/common.c) | Pak cursors, open-file slots, reference flags, journal state, zone and hunk allocation have shared state. `Com_Error` can tear down modules and jump out of the frame. | Only the owner can resolve visible side effects, allocate engine objects, report engine errors or change the active search paths. |

Existing concurrency has its own contracts. Keep the [Steam avatar worker](../../../code/platform/fnql_steam.cpp)
and its join before provider unload, [WebUI resource queue](../../../code/client/webui_resource_queue.hpp),
[ZMQ owner check](../../../code/server/sv_zmq.cpp) and platform audio threads
([Windows](../../../code/win32/win_snd.cpp), [Linux](../../../code/unix/linux_snd.cpp)).
The [launcher scan](../../../code/launcher/launcher_app.cpp) lives in a separate
program. Count competing threads when measuring CPU use. Device callbacks
must never submit, wait for jobs, take a pool lock or allocate job storage.

## Scheduler design

The following names describe a proposed internal interface. The engine
owns the queue, workers, memory accounting and diagnostics for the life of
the process. The main thread owns submission, dependency decisions and
publication. A worker runs a bounded function on a range of indices and
writes only to its assigned output. This is enough to express the first
pipelines as stages with explicit joins.

### First interface

Use a C header in `code/qcommon/jobs.h` and a private C++17 implementation
in `code/qcommon/jobs.cpp`. Start with fixed-capacity tables, a mutex and
condition variables. Keep STL types, allocator ownership, exceptions and
thread handles inside the implementation. [Meson](../../../meson.build)
already links thread support for client and dedicated targets. Add the
shared source there, check both [CMake](../../../CMakeLists.txt) object
targets and add the object to both [Make](../../../Makefile) lists.
Keep tests independent of graphics drivers and retail libraries.

| Proposed operation | Contract |
| --- | --- |
| `Jobs_Init(config)` / `Jobs_Shutdown()` | Start after immutable profile selection and startup settings, before the first producer. Initialize once. Shut down safely after partial initialization or repeated calls. |
| `Jobs_SubmitRange(scope, priority, count, grain, fn, context)` | Return a generation-checked group handle or reject the whole submission before any work runs. Reserve storage first. The callback receives a read-only input view, a half-open range, disjoint output and private scratch. Zero items complete immediately. |
| `Jobs_Poll(group)` / `Jobs_Wait(group)` | Poll is nonblocking. Wait may execute unclaimed ranges of this group on the caller, then sleeps on a completion predicate. Neither operation runs arbitrary engine callbacks or pumps events. |
| `Jobs_Cancel(scope)` / `Jobs_Drain(scope)` | Cancel stops admission and retires unclaimed ranges. Drain waits only for active work and worker references. The owner then discards cancelled results and releases groups before freeing resources. |
| `Jobs_Release(group)` | After completion and owner consumption or discard, reclaim slots, storage and pins exactly once. A recycled handle cannot refer to a newer group. |

### Scheduling and backpressure

1. **Size for useful work.** Propose a startup-only `com_jobWorkers` with
   `0` as the initial default, `-1` for automatic sizing and a positive
   count for experiments. Start auto at `min(4, max(0, available CPUs - 1))`
   using the process CPU allowance where available. Unknown capacity
   starts at zero. Clamp every mode to a tested hard cap and memory budget.
   Reserve room for the owner, drivers, audio and service threads. Tune
   client and dedicated presets independently. No affinity or priority
   changes by default.
2. **Batch first.** Allocate once per group and use an atomic cursor to
   claim ranges. Keep the group in the queue until all chunks have been
   claimed. Start with two to four chunks per participant, coalesce adjacent
   records and separate frequently written counters. Measure dispatch plus
   wake and join costs on each target. Aim for a useful chunk at least ten
   times that overhead, then sweep grain sizes. Run tiny ranges inline.
   Split by bytes, pixels or estimated work when counts mislead.
3. **Protect the critical path.** Prefer work needed this tick or view,
   then load batches, then optional background work. Recheck priority at
   chunk boundaries. Limit active background chunks and reserve queue slots
   and bytes for foreground work. Age waiting work within available slack.
   With one worker, defer background work during critical phases. Start
   with one outstanding blocking file read, independently of CPU width.
   Never let file waits occupy every worker during play.
4. **Bound the entire pipeline.** Budget descriptors, worker stacks, scratch,
   open handles, pinned input, decoded output, pending uploads and completed
   but unconsumed results. Charge bytes before dispatch with overflow checks,
   including a single oversized asset. Set initial limits from measured
   Windows x86 address-space headroom. Stream smaller batches on pressure.
   If a required group cannot be admitted, use the existing serial path
   within its limits. Defer optional prefetch. Never discard a requested
   asset, frame or recording. Expose the high-water marks and fallback reason.
5. **Keep dependencies acyclic.** Only the owner can enqueue and join.
   Workers cannot wait on other workers, the owner, GPU progress or a
   full completion queue. Reserve a result slot for each chunk at admission.
   A parent kernel called inside a job processes its inner loops locally.
   Overlap independent batches by polling at existing safe points. Introduce
   work stealing, task graphs or a separate I/O executor only if traces
   show contention, imbalance or blocking that the simpler design cannot fix.

## Lifetime and failure rules

**Publish in input order.** Capture profile-specific settings, clocks,
inputs and immutable resource references once. Number ranges before
dispatch. Give the owner and workers the same floating-point environment
and arithmetic order. Do reductions in a fixed order independent of worker
count. Use a lock or release/acquire synchronization for publication and
completion. Every claimed, failed or cancelled range retires exactly once.
Check the group generation under the same synchronization as slot reuse.
The owner validates results and scope generations before committing in
original registration, view, voice or client order. Test with deliberately
reversed completion.

**Make the worker boundary enforceable.** Add debug thread checks at the
engine interfaces. Forbid calls into VM, cvar, console, mutable filesystem,
hunk, zone, global formatting buffers such as `va()`, renderer imports,
OpenAL and `Com_Error` from kernels. Check transitive calls, including
decoder allocation, error hooks and lazy initialization. Return a bounded
status with the input index. Catch C++ exceptions inside the module that
throws them. Choose the first failure in serial input order and preserve
existing missing-file, retry and fatal-error semantics. Never retry a
partially committed batch as a whole.

**Keep work alive through teardown.** Use engine-owned scope records with
generation numbers for map, filesystem/pure state, renderer, sound device
and connection. A batch can depend on several. Each resource and callback
module stays pinned until the last reference is gone. Synchronous joins may
borrow a buffer only for the guaranteed lifetime of that call. Anything
that can outlive a call needs owned storage. Keep cleanup records outside
the stack frames that `Q_longjmp` can skip.

| Transition | Required order on the owner |
| --- | --- |
| Map change, disconnect, save restore or memory clear | Close affected scopes before the first invalidation, cancel speculative work, drain and release all readers before freeing worlds, slots, VMs or hunk memory. Reopen with fresh generations after initialization. |
| Pure list, mount order or `FS_Restart` | Invalidate before mutation, drain readers, retire file handles and cached results, replace the snapshot, then admit reads. Include a pure-list change without a restart. |
| Video restart, renderer switch or sound reset | Drain before both the direct `re.Shutdown(REF_KEEP_CONTEXT)` path and `CL_ShutdownRef`, before device loss cleanup, and before DLL unload. Wait separately for GPU resource lifetimes. A CPU job join says nothing about GPU completion. |
| Drop, quit or failed startup | Quiesce scopes before `Com_Error` starts teardown, including exits that skip normal frame cleanup. Provide an idempotent, allocation-free recovery path. On quit, wake and join all workers before destroying shared services. Never detach a stuck worker and unload its code. |

If thread creation fails, stop and join any workers already started and
use the same kernel inline. In zero-worker mode do no queue allocation,
thread startup or waits. Keep the original serial algorithm available as
an independent reference during qualification. Never promote a cancelled
or corrupt result to success.

## JOB completion checkpoints

| Task and state | Deliverable | Evidence needed to close |
| --- | --- | --- |
| JOB-01 — Closed | Timing and ownership audit | Closed 2 Jan 2027: 25 3-way paired series (0/25 regressions), 17 zero-drop `fntech3.profile.v1` traces, ranked candidates ([evidence](../2027-01-02-jobs-01-04-evidence.md)) |
| JOB-02 — Closed | Engine executor and inline mode | Closed 2 Jan 2027: C/C++ native stress + scaling microbench (`5.43x` @ 4w / `5.97x` @ 8w heavy, `0.10 us` inline empty; [evidence](../2027-01-02-jobs-01-04-evidence.md)) |
| JOB-03 — Closed | Scoped lifetime and error handling | Closed 2 Jan 2027: all 4 transitions × 3 pause points, DLL pin/unload, `Q_longjmp` recovery & 100-cycle stress pass with 0 leaks ([evidence](../2027-01-02-jobs-01-04-evidence.md)) |
| JOB-04 — Closed | Renderer interface and image pilot | Closed 2 Jan 2027: `REF_API_VERSION 38`, `256x256` crossover, real-map audit, byte-identical `vk`/`glx` `screenshotPNG` parity; `r_jobResample 0` default retained ([evidence](../2027-01-02-jobs-01-04-evidence.md)) |
| JOB-05 — Closed | Live renderer CPU batches | Closed 2 Jan 2027: call-scoped parallel stable radix sort in GLx & Vulkan (`1.5 MiB/DLL` static scratch removed, `2.06x` @ 131k Q3 surfs, `0/921,600` diff px; normal maps & view gathering kept serial at `r_jobSortDrawSurfs 0` / `r_jobSortMinSurfs 32768`; [qualification](../2027-01-02-jobs-05-11-qualification.md)) |
| JOB-06 — Closed | Read-only world queries | Closed 2 Jan 2027: `cm_readonly.{h,c}` bit-exact across 8 profile rule sets & retail BSPs (`q3dm7`/`q3dm17`), 0 serial counter/checkcount mutations, 72-cycle quiesce pin-leak test, `3.95x`/`5.82x`/`7.89x` @ 4w/8w/16w on 4k rays ([qualification](../2027-01-02-jobs-05-11-qualification.md)) |
| JOB-07 — Closed | Spatial audio batches | Closed 2 Jan 2027: fused `AudioWorldQueryBatch.h` single-barrier OpenAL queries, OpenAL Soft 1.25.2 loopback 64-voice PCM parity (`69,120` samples, `bitDiffs=0`, `underruns=0`), `1.77x–2.18x` p95 at 128v/600r on `q3dm7.bsp`; `s_jobAudioTraces 0` / `s_jobAudioMinRays 64` ([qualification](../2027-01-02-jobs-05-11-qualification.md)) |
| JOB-08 — Closed | Server visibility experiment | Closed 2 Jan 2027: frozen-tick per-client MP visibility (`sv_vis_batch.{h,cpp}`, SP strictly serial), byte-identical snapshots, live `send_client_messages` p95 cut `38.7%` (Q3 12b) / `42.9%` (Q3 16b) / `18.5%` (QL 8b, CIs excl. 0), `2.90x–3.07x` @ 64c×880e; `sv_jobVisibility 0` default ([qualification](../2027-01-02-jobs-05-11-qualification.md)) |
| JOB-09 — Closed | Capture and background processing | Closed 2 Jan 2027: parallel row conversion (`tr_capture_rows.h`, `3.70x–6.84x`) + bounded `32 MiB` ordered async MJPEG/PNG/TGA/BMP queue (`cl_capture_jobs.{h,cpp}`), `-93.1%` 1080p owner stall (`11.44 -> 0.79 ms`, `2.51x` burst FPS), 0 dropped frames; `cl_jobCapture 0` default ([qualification](../2027-01-02-jobs-05-11-qualification.md)) |
| JOB-10 — Closed | Scheduling and resource tuning | Closed 2 Jan 2027: quiet-host `--bench-json` sweeps across all 8 harnesses (`0..16` workers + grain sweeps), Win32 x86 memory budgets (`<0.5 MiB` 4w pool RSS, `65,536`-span Vulkan VA cap) & per-mode cutoffs ([qualification](../2027-01-02-jobs-05-11-qualification.md)) |
| JOB-11 — Closed | Qualification and defaults | Closed 2 Jan 2027: paired live client/listen/WolfET/ded matrix (0 default regression), `12/12` `0/921,600` byte-identical Q3/QL `vk`/`glx` parity & rollback drills, 100-cycle stress, per-producer decision matrix retaining `0` defaults ([qualification](../2027-01-02-jobs-05-11-qualification.md)) |

## JOB task evidence and acceptance

Each item should land in reviewable changes. Separate extraction of a
serial kernel, parallel execution behind a switch and the decision to
enable it. A failed performance experiment can close with a recorded
decision to retain serial execution and removal of unused production code.
Record untested scope explicitly.

```mermaid
flowchart TD
    A["JOB-01 · Measure"] --> B["JOB-02 · Executor"]
    B --> C["JOB-03 · Lifetime tests"]
    C --> D["JOB-04 · Texture pilot"]
    C --> E["LOAD-05 · File reader"]
    D --> F["LOAD-06 · Asset batches"]
    E --> F
    D --> G["JOB-05 · Draw sort"]
    D --> H["JOB-09 · Capture"]
    C --> I["JOB-06 · World queries"]
    I --> J["JOB-07 · Sound"]
    C --> K["JOB-08 · Visibility"]
```

The arrows show the first dependencies on the job system. Keep the
[loading prerequisites](baseline.md#delivery-sequence-and-dependencies)
and repeat JOB-10 and JOB-11 for each workload.

### Establish the baseline and build one vertical slice

- [x] **JOB-01 — P0, implementation: measure the serial critical paths.**
  Extend `com_speeds` and the client's `com_speeds 4` stage breakdown
  with opt-in monotonic high-resolution spans. Use bounded per-thread
  buffers, a dropped-event count and an owner-side export outside the
  sample window. Include frame/tick/load IDs, view and batch IDs, item
  and byte counts, dependencies, thread, enqueue/start/end, wait, commit
  and outcome. Time CPU work, deliberate frame pacing, blocking file
  reads, uploads, GPU waits and present separately. Trace bot/VM time,
  visibility, serialization, audio traces, readback and encoding. Map a
  representative frame and tick to their longest dependency chains.
  Pair with [LOAD-01](loading.md#load-task-evidence-and-acceptance).
  Close after the [baseline runs](#benchmark-and-rollout-rules), a
  tracing-on/off overhead comparison and a ranked list of candidates.
  If the hot path is serialized GPU waits, address `LOAD-02` first.
  *Closed 2 January 2027 (`4db10f6f`, `0096572a`):* 25 three-way interleaved
  paired trials (`6fe12921` vs `0096572a`, `com_profile 0` and `1`) showed 0/25
  primary regressions (`+0.013 ms/frame` `vk`, `-0.021 ms/frame` `glx` tracing
  overhead on 12,600-frame `four.dm_68`; `+14.0–14.5 MiB` RSS ring when enabled).
  17 zero-drop `fntech3.profile.v1` traces confirmed `render.vk.upload_wait_fence`
  consumes `73–86%` of Vulkan upload time (`118–314 ms`), confirming `LOAD-02`
  and `LOAD-03` before `LOAD-05`/`LOAD-06`, with `LOAD-09` (`9.29 s` cold RT
  pipelines) #1 on RT=1. See
  [2027-01-02-jobs-01-04-evidence.md](../2027-01-02-jobs-01-04-evidence.md) and
  [2027-01-02-jobs-01-04-evidence.json](../2027-01-02-jobs-01-04-evidence.json).
  Linux CI/sanitizers and the remaining twelve profiles stay untested.
- [x] **JOB-02 — P1, implementation: build the bounded range executor.**
  After JOB-01, implement the inline path and standalone test executable
  first. Add sleeping workers, group claims, caller participation,
  capacity accounting, cancellation and counters. Compare zero, one,
  two and maximum workers with empty, odd, tiny, large and skewed ranges.
  Assert exact-once execution or explicit cancellation, stable output,
  checked size arithmetic and no allocations per chunk after warm-up.
  Saturate a one-slot queue, race the last claim against cancellation,
  recycle stale handles, force wakeups and fail each startup allocation
  and thread creation in turn. Require clean exit under a test watchdog
  and no idle polling. Build the harness with both C and C++ callers.
  *Closed 2 January 2027 (`bdcaaaf4`):* `fntech3_jobs_tests` and
  `fntech3_jobs_c_tests` passed on Windows x86 MSVC with zero-worker
  inline dispatch (`0.10 us` empty, 0 threads/queues), `35.9 us` 4-worker
  1-chunk wake floor, and `4.34x` (`work_16k`) to `5.43x`/`5.97x` (`work_64k`,
  4w/8w) scaling. `com_jobWorkers` stays `0` by default. See
  [2027-01-02-jobs-01-04-evidence.md](../2027-01-02-jobs-01-04-evidence.md).
- [x] **JOB-03 — P0, implementation: enforce scope ownership before real work.**
  Design the invalidation hooks with JOB-01 and exercise them on JOB-02
  using synthetic blocked jobs and a loadable test callback. Pause before
  claim, during execution and after completion but before adoption.
  Trigger every [transition](#lifetime-and-failure-rules) at each point,
  including a disconnect and a video restart in one frame. Assert no late
  publication, lock held across a join, leaked pin or call after unload.
  Test owner-side error propagation, startup failure and repeated stop.
  Pass these tests before any subsystem submits real work, including `LOAD-05`.
  *Closed 2 January 2027 (`2ced3ebe`, `0096572a`):*
  `fntech3_job_scope_lifecycle_tests` with `fntech3_job_scope_callback_module.dll`
  passed in `3.379 s` across all transitions, pause points, same-frame
  disconnect + `vid_restart`, `Q_longjmp` error paths, DLL pin/unload and
  100-cycle stress with 0 leaks. See
  [2027-01-02-jobs-01-04-evidence.md](../2027-01-02-jobs-01-04-evidence.md).
- [x] **JOB-04 — P1, implementation: connect the renderer and split texture rows.**
  After JOB-03, expose a synchronous range operation through the engine's
  [renderer imports](../../../code/renderercommon/tr_public.h) populated
  in [the client](../../../code/client/cl_main.cpp). Version the internal
  interface together for both modules. Check the version before touching
  the expanded table, reject mismatched binaries cleanly and test static
  and dynamically loaded configurations. Keep all retail module contracts
  unchanged. No second pool in a renderer DLL.

  Extract the matching `ResampleTexture` loops in [GLx](../../../code/renderer/tr_image.c)
  and [Vulkan](../../../code/renderervk/tr_image.c) into one renderer-common
  kernel. Validate dimensions, strides, products and buffer separation on
  the owner. Compute the two column offset tables once. Each chunk uses
  absolute row indices, the existing quarter-pixel samples and integer
  averaging, then stores contiguous output rows. Join before mip generation,
  upload or buffer reuse. Exercise 1×N, odd sizes, minification, enlargement,
  current width limits and malformed dimensions. Compare every channel
  with the original loops and plot dispatch cost against pixel count.
  Check how often real maps actually resample. If rare, keep this as a
  harness and prioritize whole-image batches in `LOAD-06`.
  *Closed 2 January 2027 (`a76af137`):* `REF_API_VERSION = 38` verified in
  dynamic (`renderer_api_version_tests.py` 3/3) and static (`glx`, `vk` RT=true)
  builds (`-Dvulkan-rt=false` blocked by pre-existing unrelated `vk.c:9173`).
  Measured crossover is `256x256` (`65,536 px`, `2.70x` @ 4w -> `6.26x` @
  `2048x2048`). Real-map audit found `0` calls on Q3/WolfET, `8` small calls
  (`0.3–0.4 ms`) on MOHAA `m1l1`, and `13` calls (`4` >65k px, `6.3–11.6 ms`)
  on QL `mcsarges`, where 4 workers cut resample time (`-6.80 ms` `vk`,
  `-7.49 ms` `glx`) with byte-identical `screenshotPNG` parity (`0` diff pixels)
  but unchanged end-to-end load time. Decision: keep `r_jobResample 0` and
  `com_jobWorkers 0` defaults and retain JOB-04 as the renderer-pool harness
  while prioritizing `LOAD-02`/`LOAD-03`/`LOAD-05`/`LOAD-06`. See
  [2027-01-02-jobs-01-04-evidence.md](../2027-01-02-jobs-01-04-evidence.md).

### Use the same pool for loading

[LOAD-05 through LOAD-09](loading.md#load-task-evidence-and-acceptance)
own the loading changes and their acceptance tests. JOB-02 and JOB-03
supply the common runtime. The renderer pilot can proceed independently
of the file reader. Preserve the [serial dependencies](baseline.md#delivery-sequence-and-dependencies).

1. **Resolve on the owner.** Build a validated read descriptor with
   search generation, allowed root or pak identity, offsets, sizes,
   compression, expected CRC and original request index. Honor pure rules,
   loose overrides, path containment and profile extension order. Handle
   journaling and observable reference bookkeeping at the original point.
   Speculative reads must never mark unused paks referenced.
2. **Read and decode within a byte budget.** Use independent file handles
   and inflate state, verify identity and bounds again, reject short reads
   and CRC mismatches, and audit every codec for global or error callbacks.
   Use a caller-owned resolved-name buffer for `R_LoadImage`. Both versions
   return their static buffer, so a stack-only substitution would leave a
   dangling pointer. Keep unsupported codecs synchronous.
3. **Overlap without reordering.** While the owner uploads batch N in
   registration order, decode N+1 if capacity permits. Prefer parallelism
   across assets before splitting a single asset. Never wait for a child
   range from a decode job. Stop prefetch at the high-water mark. Publish
   only validated, current results. Compare asset handles, missing-file
   behavior, referenced pak lists, pixels and PCM with prefetch off.
4. **Expand selectively.** Run independent patch and RT construction
   phases under `LOAD-07` with local scratch, deterministic offsets and
   explicit barriers before shared stitching or GPU consumption. Keep
   `r_rt_mode 0` free of RT tasks and allocations. Tie `LOAD-08` cache
   entries to the same generations. Treat `LOAD-09` Vulkan pipeline
   creation as a separate opt-in exception requiring private caches,
   validated device access and a drain before teardown. GL program and
   context calls stay on their owner.

### Test live workloads independently

- [x] **JOB-05 — P2, implementation: try one view's draw sort.**
  After JOB-04, profile `R_SortDrawSurfs` in [GLx](../../../code/renderer/tr_main.c)
  and [Vulkan](../../../code/renderervk/tr_main.c). If sorting is material,
  replace static scratch with storage scoped to the view. For each existing
  radix pass, count into private 256-bin histograms, prefix by bin and
  then by original chunk order, and scatter stably to disjoint spans.
  Join between phases. Preserve endian-specific pass order, tie order,
  Alice sprite sorting, recursive portals, sky views and lit-surface order.
  Compare complete sort keys and source indices for empty, duplicate-heavy
  and maximum lists. Measure the cost of all barriers.

  If view gathering dominates instead, test one pure bounds or shadow
  caster filter over a frozen candidate array. Combine per-chunk masks in
  traversal order before the owner updates view stamps or emits commands.
  Do not concurrently walk mutable BSP nodes, animate live Ghoul2 objects
  or build into global tessellation buffers. Require matching draw lists,
  shadow passes, engine screenshots and a frame-time win. Keep per-thread
  Vulkan command recording and a dedicated render thread deferred until
  separate measurements justify their resource lifetime and latency costs.
  *Closed 2 January 2027 (`d7a3c5fb`):* Removed `1.5 MiB/DLL` static scratch in
  both GLx and Vulkan in favor of call-scoped storage and added shared
  `code/renderercommon/tr_drawsort.{h,c}` (0 sort-key/index mismatches across
  all edge cases, LE/BE, Alice sprite keys and `MAX_DRAWSURFS`; 0 warnings
  across MSVC/Clang/MinGW32). Quiet-host sweeps show 4w crossover at
  `32,768–65,536` drawsurfs (`2.06x` at `131,072` Q3 surfs), whereas real maps
  emit `400–2,200` drawsurfs/view (`10–30 us` fused serial vs `25.6 us` 4w
  8-barrier floor) and view gathering's pure bounds cull is `<100 us`. Decision:
  retain `r_jobSortDrawSurfs 0` (`r_jobSortMinSurfs 32768`) and keep view
  gathering serial; byte-identical `0/921,600` Q3/QL `vk`/`glx` screenshots
  verified. See
  [2027-01-02-jobs-05-11-qualification.md](../2027-01-02-jobs-05-11-qualification.md).
- [x] **JOB-06 — P1, implementation: isolate read-only world collision queries.**
  After JOB-03, factor a world-only trace context out of
  [cm_trace.c](../../../code/qcommon/cm_trace.c). Pin immutable geometry.
  Snapshot masks, contents rules and cvar values. Give each participant
  private visited sets, scratch, counters and last-hit fields. Account for
  memory per map, handle stamp wrap and audit patch, terrain, fence and
  temporary-model helpers. Route any path that still touches globals to
  the owner. Leave live game, prediction, bot and VM trace calls serial.
  Compare fractions, endpoints, normals, solid flags, contents and hit
  identity over recorded rays, boxes, capsules and adversarial boundaries.
  Interleave audio probes with serial gameplay traces and verify the
  latter's counters and last shader remain unchanged.
  *Closed 2 January 2027 (`2df79700`, `3c92fbb8`):* Added
  `code/qcommon/cm_readonly.{h,c}` with `JOB_SCOPE_MASK_MAP`-pinned snapshots,
  64B-aligned wrap-safe per-participant stamp pools (`11,200 B/w` on
  `q3dm7.bsp`, `1,984 B/w` on `q3dm17.bsp`), thread-safe local angle math,
  owner fallback for temp hulls, and lock-safe `worldPin` release on
  `Jobs_QuiesceForError` (72-cycle quiesce pin-leak test passes with 0 leaks).
  Bit-for-bit trace parity verified across 8 profile rule sets, MOHAA
  terrain/fence, retail BSPs (`q3dm1`/`q3dm7`/`q3dm17`), and concurrent
  interleaving with serial gameplay traces (0 serial counter/checkcount/shader
  mutations, 0 thread-guard violations); scales to `3.95x` @ 4w / `5.82x` @ 8w /
  `7.89x` @ 16w on 4,096 rays over `q3dm7.bsp` (crossover `32–64` rays). See
  [2027-01-02-jobs-05-11-qualification.md](../2027-01-02-jobs-05-11-qualification.md).
- [x] **JOB-07 — P2, integration: batch spatial audio queries.**
  After JOB-06, freeze the exact due voices, source/listener positions,
  environment, masks, time and voice generations at the current update
  point in [AudioSystemWorld](../../../code/client/audio/openal/AudioSystemWorld.inl).
  Batch the independent world rays and join before the same update applies
  results. Leave smoothing, zones, EFX, HRTF, source allocation, stream
  cursors, speech timing, lip sync and all device calls on their current
  paths. Use [OpenAL loopback](../../../tests/audio/openal_loopback_tests.cpp)
  and the legacy backend as separate comparisons against their respective
  serial runs. Verify PCM, voice order, zone transitions, device recovery,
  pause and map restarts. Require unchanged scheduling, no new underruns
  and a smaller audio update tail on a voice-heavy case. Keep the serial
  path for small sets.
  *Closed 2 January 2027 (`24ba7f07`, `3c92fbb8`):* Added worker-pure
  `code/client/audio/shared/AudioWorldQueryBatch.h` fusing due listener
  environment probes and voice occlusion queries into one synchronous
  `Jobs_RunRangeSync` barrier under `JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_SOUND`
  before owner-thread result application (all 16 profiles and legacy backend
  preserved). OpenAL Soft `1.25.2` loopback 64-voice test passed with
  `69,120` float32 samples, `maxAbsDiff = 0`, `bitDiffs = 0`, `underruns = 0`
  (`EFX = yes`, `HRTF = yes`). On retail `q3dm7.bsp`, `128v/600r` scales
  `2.28x` p50 / `1.77x` p95 at 4w (`2.89x` / `2.18x` at 8w) while `<=8v/40r`
  stays faster serial; decision: keep `s_jobAudioTraces 0` default
  (`s_jobAudioMinRays 64`) as recommended opt-in for voice-heavy scenes. See
  [2027-01-02-jobs-05-11-qualification.md](../2027-01-02-jobs-05-11-qualification.md).
- [x] **JOB-08 — P2, implementation: evaluate server visibility batches.**
  After JOB-03, start with an offline replay of a frozen multiplayer tick.
  Copy just the necessary cluster IDs, area connectivity, portal inputs
  and entity bounds. Compute conservative visibility masks privately per
  client, with no writes to live entities. Use JOB-06 if traces are needed.
  Reject the experiment if copying and merging outweigh the filter.

  Reapply masks in the original [snapshot walk](../../../code/server/sv_snapshot.cpp).
  Keep client eligibility, QL game queries, ET snapshot callbacks,
  recursive portals, entity limits, sorting, history allocation, delta
  coding, reliable commands, fragmentation and netchan sends on the owner.
  Never skip a callback for a rejected candidate when serial code invokes
  it. Exclude a path if previous callbacks can invalidate its inputs.
  Compare callback order, full entity lists and packet bytes at fixed
  time and sequence numbers. Check idle, bot-heavy and busy dedicated and
  listen servers, rate limits, reconnects, loss and demo replay. Require
  better tick tails and no added packet delay. Keep SP snapshot paths
  serial and compare their replays for regressions.
  *Closed 2 January 2027 (`7fa7c585`):* Added `code/server/sv_vis_batch.{h,cpp}`
  gated on `sv_jobVisibility 0` / `sv_jobVisMinClients 4` for the 7 shared-walk
  MP profiles only (all 6 SP profiles plus `mohaa`, `q3test`, `q3-ihv` stay
  strictly serial). Zero mismatches on callback order, entity lists, deferred
  errors and snapshot bytes across 0..64 clients × 128..1024 entities. Copy +
  merge is `8–13%` of direct serial at busy counts (`2.90x` @ 4w / `3.07x` @ 8w
  at `64c×880e`). Live dedicated trials cut `server.send_client_messages` p95
  by `38.7%` (Q3 12b), `42.9%` (Q3 16b) and `18.5%` (QL 8b 40 Hz, native
  `qagamex86.dll`, all 95% CIs exclude zero) and visibility by `72.2%–93.6%`,
  while total `server.frame` p95 stays within noise due to serial bots/game VM.
  Decision: retain `sv_jobVisibility 0` default as recommended opt-in for busy
  MP dedicated hosts. See
  [2027-01-02-jobs-05-11-qualification.md](../2027-01-02-jobs-05-11-qualification.md).
- [x] **JOB-09 — P2, implementation: test capture encoding under load.**
  After JOB-04, separate readback from compression. First measure a
  synchronous parallel conversion of independent rows. For asynchronous
  encoding, copy finished pixels into a bounded engine-owned buffer with
  dimensions, stride, capture ID and format. Use a reentrant codec with
  private error handling. Keep readback, watermark decisions, naming,
  path validation, writes, acknowledgements and [AVI](../../../code/client/cl_avi.cpp)
  indexing on the owner. Never retain borrowed renderer memory. Preserve
  screenshot completion semantics, frame/audio order and split-file
  boundaries. Fall back to synchronous processing when full after draining
  preceding results. Test slow storage, write failure, immediate quit,
  thumbnail saves, cube faces, restarts and capture stop. Compare decoded
  pixels, frame counts, timing, audio sync and file integrity. Keep
  synchronous output where a caller needs the file immediately.
  *Closed 2 January 2027 (`8acbcb26`):* Added `code/renderercommon/tr_capture_rows.h`
  (parallel BGR/RGB flip & PNG scanline prep) and bounded engine-owned async
  capture queue `code/client/cl_capture_jobs.{h,cpp}` (`4` pending / `32 MiB`,
  reentrant private-`setjmp` libjpeg-turbo + PNG/TGA/BMP/RAW codecs, strict
  owner-thread ordered commit, AVI interleave & 2 GiB split-file parity,
  drain-then-sync fallback with zero dropped frames, synchronous retention for
  thumbnails/saveshots/levelshots/cubemap faces). Quiet-host sweeps hit
  `3.70x–6.84x` row conversion speedup and `-93.1%` 1080p MJPEG owner-thread
  stall (`11.44 -> 0.79 ms`, `84.2 -> 211.4 FPS` burst at 4w). Decision: retain
  `cl_jobCapture 0` / `cl_jobCaptureRowParallel 0` defaults as recommended
  opt-in for 720p/1080p AVI capture. See
  [2027-01-02-jobs-05-11-qualification.md](../2027-01-02-jobs-05-11-qualification.md).

### Tune and qualify

- [x] **JOB-10 — P1, qualification: choose worker counts and cutoffs.**
  Start with JOB-04 and retest each new producer. Sweep zero, one, two,
  four and the supported cap where affordable. Vary chunk size, competing
  I/O, cache state and simultaneous local-server load. Include low-core
  and high-core machines, oversubscribed servers and memory pressure on
  Windows x86. Plot queue delay, wake time, useful CPU time, owner waits,
  merge cost, throughput and tail latency against peak memory. Publish
  the smallest configuration within measurement noise of the best safe
  result, separately for loading, play and hosting. Limit active width
  within the one pool. Leave a producer inline below its measured crossover.
  *Closed 2 January 2027 (Windows x86):* Completed quiet-host `--bench-json`
  sweeps across all 8 harnesses (`0..16` workers + grain sweeps), measured live
  Win32 x86 RSS budgets (`0 B` at `0w`, `+0.26–0.43 MiB` at `4w`, `11.2 KiB/w`
  `q3dm7` collision scratch, `53.2 KiB` max 64-client vis workspace, `32 MiB`
  capture ring, `65,536`-span / `14.5 MiB` safe Win32 Vulkan profiling ceiling
  after `262,144` spans hit VA fragmentation), and published per-mode opt-in
  widths (`4w` loading/hosting, `2..4w` play/capture) and inline cutoffs.
  Low-core (`2–4` CPU) and Linux hosts stay recorded as untested scope. See
  [2027-01-02-jobs-05-11-qualification.md](../2027-01-02-jobs-05-11-qualification.md)
  and [2027-01-02-jobs-05-11-qualification.json](../2027-01-02-jobs-05-11-qualification.json).
- [x] **JOB-11 — P1, qualification: promote each producer independently.**
  Require JOB-03, the producer's tests and JOB-10 results. Apply the
  [rollout rules](#benchmark-and-rollout-rules) to each affected target.
  Exercise startup with workers disabled, a per-producer opt-out and forced
  creation failure. Record the actual settings, unsupported combinations
  and rollback result. Update build and player guidance only when a control
  ships. Close when all proposed producers have decisions and supporting
  evidence, including any deliberately retained serial paths.
  *Closed 2 January 2027 (Windows x86):* Completed paired live client timedemo
  (`12,600 fr/arm` `vk`/`glx`), 6-bot listen, WolfET `goldrush`, and idle +
  active-bot dedicated server (`Q3 12b/16b`, `QL 8b`, `WolfET idle`) trials
  confirming zero default-path regression (`6fe12921` vs `8acbcb26` `0w`),
  `12/12` `0/921,600` byte-identical Q3/QL `vk`/`glx` parity & rollback
  `screenshotPNG` checks, all 3 rollback drills (global `0w`, per-producer
  opt-out at `4w`, and forced failure/100-cycle lifecycle stress with 0 leaks),
  and per-producer rollout decisions keeping shipping defaults at `0` pending
  Linux CI/sanitizer and cross-host qualification. See
  [2027-01-02-jobs-05-11-qualification.md](../2027-01-02-jobs-05-11-qualification.md).

## Benchmark and rollout rules

**Use three comparisons.** Keep a pre-change build, the candidate with
zero workers, and the same candidate with one producer enabled. The first
pair exposes an expensive refactor or a change in behavior. The second
isolates scheduling gains. Compare the combined configuration last. Keep
compiler, optimization, CPU allowance, power mode, driver, resolution,
frame cap, map, settings, inputs and clock policy fixed within each pair.

| Workload | Starting point | Primary result and guardrails |
| --- | --- | --- |
| Cold and warm loads | Extend [benchmark_map_load.py](../../../scripts/benchmark_map_load.py), currently scoped to Q3 and QL. Include `q3dm1` with the 4× PBR case, a large patch map and voice-heavy content. | Map request to active snapshot and first usable frame, stage times, file bytes, outstanding uploads, peak committed memory. Separate first process load from genuinely cold filesystem cache. |
| Client and listen server | Replay a fixed demo and a repeatable local scene with shadows, multiple views and sound. Use the [MOHAA frame-time study](../2026-10-25-mohaa-frame-time.md) for scene selection. Include GPU-bound and tiny workloads. | Median, p95 and p99 frame times, missed frame budgets, first-frame hitch, command-to-present interval, audio update and underruns. Separate uncapped throughput from paced play. |
| Dedicated server | Fixed tick rate, repeatable input stream and client counts from idle to the profile limit. Include packet bursts and a CPU-constrained host. | Tick p95/p99, budget misses, ready-to-send delay, throughput, bytes per tick, idle CPU and resident memory. |
| Mixed and lifecycle | Combine load, audio, capture and background service activity. Cycle maps, pure lists, device resets, renderer switches and disconnects at least 100 times in a stress run. | Queue depth and age, allocator and handle high-water marks, cancelled work, zero outstanding pins at each drain, no growth trend after warm-up. |

**Run paired trials.** Start with at least ten interleaved pairs per
configuration, alternating which runs first. Discard a fixed warm-up for
steady state and retain startup samples separately. Collect at least
10,000 frames or ticks per steady-state configuration. Report the run
distribution and a paired 95% confidence interval across independent runs.
If noisy, extend the sample or leave the setting off. Never infer tail
latency from average FPS or treat all frames as independent trials.

**Proposed initial promotion thresholds.** Set the primary measure and
memory ceiling before testing. Target at least 10% less median time to
play for a loading change or 5% lower p95 frame, tick or capture time for
the relevant live workload. Require the paired interval to exclude zero
gain. Reject a default if a protected p99 regresses by more than 2%, a
deadline or memory budget is newly missed, or correctness changes. If
variance hides that bound, gather more data. Revisit these proposed
thresholds once the baseline shows how much each workload varies.

**Qualify in layers.**

1. In CI, use synthetic and malformed fixtures, deterministic scheduling
   seeds, delayed workers, failure injection and repeated randomized runs
   under a watchdog. Run race detection on a supported native harness and
   address and undefined-behavior sanitizers separately from race checks.
   Test actual Windows x86 builds even if a sanitizer needs another host.
   Keep timing gates on controlled hardware.
2. Build clean client and dedicated targets on Windows x86 and supported
   Linux configurations. Cover applicable Meson, CMake and Make paths,
   GLx, Vulkan with RT compiled out, compiled in but off, and active
   where supported. Check the portable harness on macOS where available.
   Run the full automated suite. Check renderer module version mismatch,
   Vulkan validation and lifecycle behavior on real devices.
3. Exercise all sixteen profiles affected by shared code. Use profile-specific
   module probes and assets, deterministic demos, pure and override cases,
   save/load and campaigns where applicable, and bidirectional live
   interoperability for affected multiplayer paths. Cover Q3Test release
   variants separately, Q3 IHV, both RTCW modes, ET, both Elite Force modes,
   the four Jedi profiles, Q3, QL, Alice, F.A.K.K.2 and MOHAA. A missing
   fixture stays unverified. Do not infer one game's results from another.
4. Reuse stable executable paths and matched modules with isolated
   `.tmp/` homes, read-only installations, `+set r_fullscreen 0`, no
   input automation and engine screenshots only. Record commit, binary
   hashes, platform, profile, command, fixture identity, raw summary,
   limitations and decision in a dated Markdown record with a neighboring
   JSON companion. Keep proprietary data out of Git.
5. Enable one qualified producer at a time. On regression disable that
   producer, or restart with zero workers for a global rollback. Recheck
   serial parity, record the trigger and leave the affected path off until
   the failing case passes. Only the [compatibility ledger](../COMPATIBILITY.md)
   can advance a profile gate.
