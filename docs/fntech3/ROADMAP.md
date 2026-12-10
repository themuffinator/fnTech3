# fnTech3 development roadmap

This is fnTech3's brief active development index: where each engineering track
stands and what is still open. Each category's full checkpoints, task
checkboxes, acceptance conditions and dated evidence live in its own document
under [`roadmap/`](roadmap/), linked from its section below.

- [Maintaining the roadmap](roadmap/maintaining.md): layout rules, stable task
  IDs, priority definitions and how to add, update and close items.
- [Baseline and dependencies](roadmap/baseline.md): behavior and invariants to
  preserve, delivery stages and task dependencies.
- [Compatibility ledger](COMPATIBILITY.md): authoritative per-profile gate
  matrix, evidence levels and release sign-off for all sixteen game profiles.
- [RTX parity inventory](RTX_Q2RTX_PARITY.md): Vulkan path-tracing feature
  comparison and remaining Q2RTX parity gaps.

Status reconciled on 10 December 2026 against the task checkboxes and source
tree. Uncommitted work and other branches are not credited.

## Progress overview

| Measure | Result |
| --- | --- |
| Roadmap tasks closed | **0 / 9** (9 open) |
| Categories | 1: 0 complete, 0 partial, 1 not started |
| Profile compatibility gates | Tracked separately in [COMPATIBILITY.md](COMPATIBILITY.md) (no profile has full sign-off) |

Completion estimates are engineering judgments, accurate to about ±10 points,
not measured effort; do not average them. See
[completion estimates](roadmap/maintaining.md#completion-estimates).

| Category | Estimate | Closed | Main remaining work |
| --- | ---: | ---: | --- |
| [Loading and asset pipeline (LOAD)](#loading-and-asset-pipeline) | 0% | 0 / 9 | Load-stage profiling, batched Vulkan staging, single-pass image stats and O(1) lookup index, PNG/patch/BSP fixes, worker pool and parallel pak I/O, parallel world/PBR/audio/RT/geometry loading, cross-map retention, DDS/KTX2, >2048 textures, parallel pipeline/shader warming |

## Priorities and sequence

**P0** establishes safety, truthful scope and baseline measurements, **P1**
closes high-impact runtime or product gaps, **P2** adds broader measured
improvements and modern format support, and **P3** is optional or deferred
exploration. Independent workstreams may run in parallel; each increment
passes through the same stages:

1. **Baseline and measurement**: establish reproducible stage timings,
   invariants and regression harnesses before optimizing.
2. **Low-risk serial wins**: eliminate redundant work, stalls and quadratic
   passes without changing concurrency contracts.
3. **Parallel loading infrastructure**: add bounded worker pools and
   thread-safe read-only pak/file I/O with deterministic single-thread
   fallback.
4. **Cross-map persistence, formats and compilation**: add cross-map caches,
   compressed GPU texture formats and parallel pipeline/shader compilation.
5. **Cross-profile verification**: validate determinism, pure-server rules,
   malformed inputs and measured speedups across affected profiles and both
   renderers (`glx`, `vk` and `vk` RT).

Stage membership and dependencies between tasks are in
[delivery sequence and dependencies](roadmap/baseline.md#delivery-sequence-and-dependencies).

## Loading and asset pipeline

Map, asset, shader and Vulkan RT world loading is currently single-threaded
with per-texture Vulkan upload stalls, redundant full-res image re-decoding,
scalar PNG decoding, missing-file syscall storms during PBR companion probing,
$O(S^2)$ patch stitching and full texture/shader teardown between maps. All
nine tasks remain open.

- **LOAD-01** Load-stage profiling instrumentation and baseline measurements. *P0, not started.*
- **LOAD-02** Batched Vulkan staging ring and lightmap/RT upload coalescing. *P1, not started.*
- **LOAD-03** Single-pass image pixel stats and O(1) asset/companion lookup index. *P1, not started.*
- **LOAD-04** Fast PNG decoding, linear-time Bezier patch stitching and duplicate-free local BSP loading. *P1, not started.*
- **LOAD-05** Engine worker thread pool and thread-safe read-only pak/file reader. *P1, not started.*
- **LOAD-06** Parallel world texture, PBR companion, model and audio precaching. *P1, not started.*
- **LOAD-07** Parallel map geometry, collision patches and off-frame-1 Vulkan RT world build. *P2, not started.*
- **LOAD-08** Cross-map asset retention, DDS/KTX2 compressed textures and >2048 texture support. *P2, not started.*
- **LOAD-09** Parallel cold Vulkan pipeline warming and GLX shader caching. *P2, not started.*

Checkpoints, acceptance and evidence: [roadmap/loading.md](roadmap/loading.md).
