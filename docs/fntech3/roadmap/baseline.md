# Roadmap baseline and dependencies

Part of the [fnTech3 development roadmap](../ROADMAP.md): review provenance,
engine invariants and baseline behavior that roadmap work must preserve,
delivery stages, and cross-task dependencies.

## Review provenance

Initialized on 10 December 2026 from source inspection of `main` through
`94ec8326` (curated 4x PBR material pack evidence for `q3dm1` on top of the
unified Vulkan renderer / path tracer merge `cf49c009`). Uncommitted changes
and other branches are not credited. This initial audit establishes Source
evidence for the loading pipeline bottlenecks; no runtime load benchmarks have
been recorded yet (tracked as `LOAD-01`).

## Current baseline to preserve

All roadmap work must uphold the twelve architecture invariants in
[AGENTS.md](../../../AGENTS.md) and preserve the working boundaries below:

| Area | Current implementation and boundary |
| --- | --- |
| Immutable profiles | Sixteen profiles across ten games selected once before filesystem, network, module or renderer startup (`Com_InitGameProfile`). No optimization may mix contracts across profiles or alter pure-pak admission. |
| Retail modules and assets | Engine-only distribution: user-supplied retail installations stay strictly read-only. Retail QVMs and Windows x86/native DLLs cannot be rewritten; loading optimizations operate behind engine/renderer/audio/VFS boundaries without changing module ABIs, wire codecs, save formats or demo determinism. |
| Renderers | Two supported renderer modules (`glx` and `vk`, with Vulkan path tracing built into `vk` behind `-DUSE_VULKAN_RT` and zero-overhead `r_rt_mode 0` default). Features adapt each profile's data into fnTech3's shared systems (invariant 11). |
| Engine allocators | `Hunk_Alloc`, `Hunk_AllocateTempMemory` (LIFO stack) and `Z_Malloc` ([`code/qcommon/common.c`](../../../code/qcommon/common.c)) are single-threaded. Worker threads must use standard heap or thread-local scratch and commit final engine objects on the main thread. |
| Filesystem and pak I/O | `FS_ReadFile` ([`code/qcommon/files.c`](../../../code/qcommon/files.c)) mutates shared `pack_t::handle` (`unz_s`), global `fsh[]` and temp hunk memory. Parallel reads require a read-only reader over an immutable searchpath snapshot preserving `FS_PakIsPure`, override precedence and profile-specific lookup rules (such as Ritual's `.ftx`-before-`.tga`). |
| Loader static scratch | `R_LoadImage` returns a pointer to `static char localName`. Give the caller storage for the result. Replace `va()` rotating buffers and `cm_patch.c` static arrays with private scratch before off-thread execution. |
| GPU context rules | OpenGL uploads remain on the main context thread; Vulkan image creation/binding (`allocate_and_bind_image_memory`) stays serialized or explicitly synchronized while uploads batch through a staging ring. |

## Engine multithreading and jobs

The [jobs track](jobs.md) owns the shared executor. The loading track owns
the file reader and adoption of assets. Preserve frame order, module and
device ownership, and deterministic output across worker counts. The
[source review](jobs.md#what-runs-where-today) records the boundaries at
`ab81cc79`. All eleven tasks (`JOB-01` through `JOB-11`) closed on
2 January 2027 (`4db10f6f`..`3c92fbb8`) on Windows x86 with evidence in
[2027-01-02-jobs-01-04-evidence.md](../2027-01-02-jobs-01-04-evidence.md) and
[2027-01-02-jobs-05-11-qualification.md](../2027-01-02-jobs-05-11-qualification.md);
`com_jobWorkers 0` and all per-producer switches remain `0` by default pending
Linux CI/sanitizer and cross-host qualification, and the traces confirm
`LOAD-09`, `LOAD-02`, `LOAD-03`, `LOAD-05` and `LOAD-06` as the top remaining
loading targets.

| Work | Required predecessor or boundary |
| --- | --- |
| Measurement | Pair JOB-01 with LOAD-01. Rank loading, frame and tick bottlenecks separately. |
| Shared runtime | JOB-01 precedes JOB-02. Design JOB-03 alongside the executor and pass its lifetime tests before production jobs run. |
| First integrations | JOB-04 and LOAD-05 can proceed independently after JOB-03. Use the JOB-04 renderer interface for renderer jobs in LOAD-06, LOAD-07 and LOAD-09. |
| Live play and hosting | JOB-05 and JOB-09 follow JOB-04. JOB-06 follows JOB-03 and gates JOB-07. JOB-08 can start after JOB-03 and needs JOB-06 only for traces. |
| Promotion | Repeat JOB-10 and JOB-11 for each producer and for the combined configuration. No producer inherits another's speedup or qualification. |

## Quake Live on Linux

The [QLINUX track](ql-linux.md) follows the same task IDs as FnQL. Its
first comparison uses fnTech3 at `a4be501b`. Share observations about the
retail files, then qualify each engine separately. fnTech3's [build
rules](../../../BUILD.md) still limit shared builds to x86. Portability code
alone does not enable an architecture. Keep the other fifteen profiles'
installation, service and module choices unchanged.

| Work | Required predecessor or boundary |
| --- | --- |
| Hosting | QLINUX-03 has direct retail joins on both x86 servers. Keep those sessions passing while checking listing and browser joins. Shared builds remain x86. |
| New targets | ARM64 hosting (QLINUX-04) uses FnQL-game under QEMU. It needs a native Steam runtime and hardware validation. Any new target needs its own CI, installation and release evidence. |
| Operators | QLINUX-05 can start independently of Steam. QLINUX-06 needs the extension interface, plugin survey and licensing decision. Game-owned events need a separate module agreement. |
| Client | QLINUX-07 can investigate WebUI resources independently. QLINUX-08 needs service, browser, architecture and module decisions. QLINUX-09 needs a separate target review. QLINUX-10 gates claims about playing on unchanged retail pure servers. |

## Delivery sequence and dependencies

| Stage | Work to conduct | Exit condition |
| --- | --- | --- |
| 1. Baseline and measurement | `LOAD-01` | Reproducible load-stage timings recorded for a 4x PBR case and large/complex maps across profiles on isolated `.tmp/` homes. |
| 2. Low-risk serial wins | `LOAD-02`, `LOAD-03`, `LOAD-04` | Per-texture Vulkan stalls, redundant image re-decodes, missing-file syscall storms, scalar PNG bottlenecks, $O(S^2)$ patch stitching and duplicate local BSP reads/translations are removed with unchanged rendering and demo parity. |
| 3. Parallel loading infrastructure | `JOB-02` through `JOB-04`, `LOAD-05` through `LOAD-07` | One bounded worker pool and a read-only pak reader support deterministic serial fallback. Parallel loading shows measured wall-clock wins and zero race or leak findings. |
| 4. Cross-map persistence, formats and compilation | `LOAD-08`, `LOAD-09` | Cross-map shader/texture reuse, DDS/KTX2 BCn loading, >2048 texture support and parallel cold pipeline/GLSL compilation land without breaking pure-server or profile isolation. |
| 5. Cross-profile verification | Applicable verification across all closed `LOAD-*` items | Clean Windows x86 and Linux builds (with `vulkan-rt=true` and `false`), full automated suite, malformed-input/pure tests and dated before/after runtime evidence under `docs/fntech3/`. |

Important task dependencies:

| Work | Required predecessor or boundary |
| --- | --- |
| All loading optimizations (`LOAD-02` through `LOAD-09`) | `LOAD-01` establishes the per-stage baseline so each optimization is justified by measured wall-clock reduction rather than guesswork. |
| Parallel world, PBR, model and audio precaching (`LOAD-06`) | Depends on `LOAD-05` (worker pool + thread-safe read-only pak reader), `LOAD-02` (batched Vulkan staging so worker decode overlaps GPU upload), and `LOAD-03` (single-pass pixel stats and O(1) lookup index so workers do not re-decode or hit OS miss storms). |
| Parallel map geometry, collision patches and RT world build (`LOAD-07`) | Depends on `LOAD-05` (worker pool and thread-local `cm_patch.c` scratch) and `LOAD-04` (indexed patch grouping so LOD groups stitch independently in parallel). Moving `RT_BuildWorld` off frame 1 must preserve `r_rt_mode 0` zero overhead and `vk_rt_invalidate` lifecycle safety. |
| Cross-map asset retention (`LOAD-08`) | Must strictly invalidate or partition cached shader texts, decoded images and GPU textures on `FS_Restart`, `fs_game` changes, pure-pak changes, profile switches or `vid_restart` format/color-space changes. |
| DDS/KTX2 and >2048 textures (`LOAD-08`) | Must preserve `IMGFLAG_COLORSPACE_DATA` / sRGB decode rules, RT normal-map tangent/Z reconstruction, OpenGL/Vulkan format capability checks and safe fallback to `png`/`tga`/`jpg`. |
| Parallel pipeline and GLSL compilation (`LOAD-09`) | Must keep existing `cache/vkpc_*.bin` validation bounds and deterministic fallback when `VK_KHR_deferred_host_operations`, `GL_ARB_parallel_shader_compile` or `GL_ARB_get_program_binary` are absent. |
