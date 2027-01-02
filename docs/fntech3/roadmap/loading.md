# Loading and asset pipeline

Part of the [fnTech3 development roadmap](../ROADMAP.md), which carries the
summary and the open-task list. This document holds the full checkpoints,
acceptance conditions and evidence; update both together, as
[maintaining the roadmap](maintaining.md) describes.

Key source areas: [`code/qcommon/files.c`](../../../code/qcommon/files.c),
[`code/qcommon/cm_load.c`](../../../code/qcommon/cm_load.c),
[`code/qcommon/cm_patch.c`](../../../code/qcommon/cm_patch.c),
[`code/renderer/tr_image.c`](../../../code/renderer/tr_image.c),
[`code/renderer/tr_bsp.c`](../../../code/renderer/tr_bsp.c),
[`code/renderercommon/tr_image_png.c`](../../../code/renderercommon/tr_image_png.c),
[`code/renderercommon/tr_mohaa_world.c`](../../../code/renderercommon/tr_mohaa_world.c),
[`code/renderercommon/tr_wolfet_lightmap_load.h`](../../../code/renderercommon/tr_wolfet_lightmap_load.h),
[`code/rendererglx/glx_material.cpp`](../../../code/rendererglx/glx_material.cpp),
[`code/renderervk/vk.h`](../../../code/renderervk/vk.h),
[`code/renderervk/vk.c`](../../../code/renderervk/vk.c),
[`code/renderervk/tr_image.c`](../../../code/renderervk/tr_image.c),
[`code/renderervk/tr_bsp.c`](../../../code/renderervk/tr_bsp.c),
[`code/renderervk/tr_shader.c`](../../../code/renderervk/tr_shader.c),
[`code/renderervk/rt/rt_backend.c`](../../../code/renderervk/rt/rt_backend.c),
[`code/renderervk/rt/rt_bvh.c`](../../../code/renderervk/rt/rt_bvh.c),
[`code/renderervk/rt/rt_lights.c`](../../../code/renderervk/rt/rt_lights.c),
[`code/renderervk/rt/rt_material.c`](../../../code/renderervk/rt/rt_material.c),
[`code/client/cl_main.cpp`](../../../code/client/cl_main.cpp),
[`code/client/cl_jpeg.cpp`](../../../code/client/cl_jpeg.cpp),
[`code/client/DecodedImageCache.h`](../../../code/client/DecodedImageCache.h),
[`code/client/audio/openal/AudioSystemBackend.inl`](../../../code/client/audio/openal/AudioSystemBackend.inl),
[`code/client/audio/openal/AudioSystemWorld.inl`](../../../code/client/audio/openal/AudioSystemWorld.inl).

## LOAD completion checkpoints

**Estimate: 0%; 0/9 tasks closed (10 December 2026).** Source audit completed
across the filesystem, collision loader, GL/GLx renderer, unified Vulkan/RT
renderer and OpenAL audio backend. All map and asset loading currently runs
single-threaded; `LOAD-01` through `LOAD-09` sequence baseline profiling,
low-risk serial fixes, parallel worker pipelines, cross-map retention,
compressed GPU texture formats and parallel pipeline/shader warming.

| Task / state | Completed points and evidence | Remaining completion subpoints |
| --- | --- | --- |
| LOAD-01 — Not started | Source audit completed (10 December 2026); no timed baseline captures yet. | Add opt-in per-stage load timing instrumentation; record repeatable cold/warm baselines on a 4x PBR pack (`q3dm1`) and large/complex maps across profiles. |
| LOAD-02 — Not started | None yet. | Implement/harden multi-buffered Vulkan ring staging (`USE_UPLOAD_QUEUE` in `vk.h`/`vk.c`); assemble merged lightmaps in RAM before one upload (`R_LoadMergedLightmaps`); coalesce `RT_BuildWorld` static buffer uploads. |
| LOAD-03 — Not started | None yet. | Store average RGBA and bright-texel stats on `image_t` during initial decode to eliminate `R_ImageAverageColor`/`R_ImageSums` disk re-decodes; build an O(1) per-searchpath file/extension index to eliminate PBR companion `Sys_FOpen` miss storms. |
| LOAD-04 — Not started | None yet. | Optimize `tr_image_png.c` (hoist filter/pixel switches, remove redundant IDAT copy) or adopt a GPLv2-compatible SIMD PNG/`zlib-ng` path; bucket `R_StitchAllPatches`/`R_FixSharedVertexLodError` over `SF_GRID` surfaces by `(lodOrigin, lodRadius)`; reuse read/translated BSP data between `CM_LoadMap` and `RE_LoadWorldMap` locally. |
| LOAD-05 — Not started | None yet. | Use the JOB-02 pool and JOB-03 lifetime rules for read-only pak and loose-file access. Preserve `FS_PakIsPure` and profile precedence. Remove static scratch in `R_LoadImage` and `cm_patch.c`. |
| LOAD-06 — Not started | None yet. | Prefetch world shaders + PBR companion maps from `LUMP_SHADERS`, WolfET external lightmaps and gamestate `CS_MODELS`/`CS_SOUNDS`; decode/resample/mipmap/stats on workers with batched main-thread GPU/OpenAL adoption. |
| LOAD-07 — Not started | None yet. | Parallelize `CMod_LoadPatches`, `ParseMesh` Bezier subdivision, per-LOD-group stitching and `R_MOHAABuildWorld`; parallelize compute SAH BVH (`RT_BvhAppend`), `RT_BuildLightGrid`, `RT_ExtractWorld` and `RT_MapPrimitiveLights`, overlapped with GPU BLAS builds and moved off frame 1. |
| LOAD-08 — Not started | None yet. | Retain parsed `.shader`/`.shaderx` text index and LRU GPU textures across map changes; extend `DecodedImageCache` beyond JPEG with hashed keys; add DDS/KTX2 (BCn) support; lift `MAX_TEXTURE_SIZE = 2048`; evaluate GPU mipmaps and remove extra staging copies in `generate_image_upload_data`. |
| LOAD-09 — Not started | None yet. | Parallelize cold `vk_warm_pipelines` via per-thread `VkPipelineCache` + `vkMergePipelineCaches`; use `VK_KHR_deferred_host_operations` and batched `vkCreateComputePipelines` in `RT_EnsurePipelines`; add `GL_ARB_parallel_shader_compile` and `GL_ARB_get_program_binary` caching in `GLX_Material_PrecachePrograms`. |

## LOAD task evidence and acceptance

- [ ] **LOAD-01 — P0, qualification: load-stage profiling instrumentation and baseline measurements.**
  Add an opt-in developer timing breakdown covering pk3/file I/O, image decode,
  resampling/mipmapping, GPU upload, `.shader` script scanning, BSP/patch/VBO
  build, RT BVH/BLAS/light-grid build, pipeline/GLSL warming and audio decode.
  Record repeatable cold and warm baselines on isolated `.tmp/` homes against
  read-only retail installs for at least (a) `q3dm1` with a 4x PBR pack in
  `vk` (`r_rt_mode 0` and `1`) and `glx`, and (b) large/complex maps including
  WolfET external lightmaps, MOHAA terrain/static models and patch-heavy
  Q3/JKA maps. Store the baseline record and JSON companion under
  `docs/fntech3/`.
- [ ] **LOAD-02 — P1, implementation: batched Vulkan staging ring and lightmap/RT upload coalescing.**
  Replace the per-image synchronous `begin_command_buffer()` ->
  `vkQueueSubmit` -> `vkWaitForFences` stall in `vk_upload_image_data`
  (`code/renderervk/vk.c`; `USE_UPLOAD_QUEUE` currently disabled in `vk.h`)
  with a bounded, multi-buffered ring staging uploader that batches transfers
  and layout transitions. Assemble merged lightmap atlases in CPU memory
  before uploading once in `R_LoadMergedLightmaps` (`code/renderervk/tr_bsp.c`)
  instead of issuing one synchronous sub-image upload per 128x128 tile, and
  coalesce `RT_BuildWorld`'s static buffer uploads (`rt_backend.c`) into a
  single transfer submission. Acceptance: zero Vulkan validation errors,
  byte-identical raster/RT screenshots and measured load-time reduction on
  high-texture-count maps.
- [ ] **LOAD-03 — P1, implementation: single-pass image pixel stats and O(1) asset/companion lookup index.**
  Compute and store average RGBA (and bright-texel stats or a small proxy
  where needed) on `image_t` during initial image load so `R_ImageAverageColor`
  (`tr_image.c`), `R_ImageSums` (`tr_image.c`), `RT_ImageAverage` and
  `RT_ImageBright` (`rt_material.c`) stop re-reading and re-decoding
  already-loaded images from disk/pk3. Add an in-memory per-searchpath file
  and extension index rebuilt on `FS_Restart` / pure-pak updates so
  `R_RtFindMaterialMaps` companion probes (up to 11 suffixes x 7-8 extensions)
  and `R_LoadImage` extension fallbacks avoid OS `Sys_FOpen` syscall storms on
  misses while preserving exact pure/override and profile precedence (including
  Ritual `.ftx`-before-`.tga`). Acceptance: unit tests for pure/override/miss
  parity, zero image re-decodes during RT material/light setup and measured
  probe-time reduction.
- [ ] **LOAD-04 — P1, implementation: fast PNG decoding, linear-time Bezier patch stitching and duplicate-free local BSP loading.**
  Eliminate the inner-loop `switch (FilterType)` in `UnfilterImage`, the
  per-pixel `ConvertPixel` switch in `DecodeImageNonInterlaced` and the extra
  IDAT buffer copy in `code/renderercommon/tr_image_png.c` (or adopt a
  GPLv2-compatible SIMD-capable PNG decoder / `zlib-ng` backend). Replace the
  nested $O(S^2)$ all-surface scans in `R_StitchAllPatches` and
  `R_FixSharedVertexLodError` (`code/renderer/tr_bsp.c` and
  `code/renderervk/tr_bsp.c`) with a dedicated `SF_GRID` index bucketed by
  `(lodOrigin, lodRadius)` / overlapping bounds producing identical stitched
  geometry. Share or reuse the loaded/translated BSP buffer between
  `CM_LoadMap` and `RE_LoadWorldMap` on local play so non-IBSP-46 formats
  (`RBSP`, `FAKK`, `MOHAA`, `Q3Test`, `IHV`) are not read, CRC-checked and
  translated twice. Acceptance: fuzz/malformed-PNG regression coverage,
  identical stitched patch vertices/LOD errors across complex maps and
  verified multi-profile local map loads.
- [ ] **LOAD-05 — P1, implementation: integrate the shared worker pool and thread-safe read-only pak/file reader.**
  Integrate the bounded, portable engine pool and its serial fallback from
  [JOB-02 and JOB-03](jobs.md#establish-the-baseline-and-build-one-vertical-slice).
  Follow the [loading sequence](jobs.md#use-the-same-pool-for-loading).
  Add a read-only parallel pak and loose-file reader built over an
  immutable searchpath snapshot (per-worker OS handles / offset reads +
  thread-local `z_stream` + `FS_ZipPayloadMatches` CRC32) that honors
  `FS_PakIsPure` and override order without touching `Hunk_*`, `Z_*`, shared
  `pack_t::handle` or `fsh[]`. Give `R_LoadImage` caller-owned storage for the
  name it returns and give each worker private scratch for `cm_patch.c`.
  Acceptance: unit/stress tests covering concurrent pk3 decompression,
  corrupt-CRC rejection, pure enforcement, cancellation on map-change/shutdown
  and exact parity between threaded and single-threaded modes.
- [ ] **LOAD-06 — P1, implementation: parallel world texture, PBR companion, model and audio precaching.**
  Built on `LOAD-02`, `LOAD-03` and `LOAD-05`: resolve unique world image and
  RT PBR companion names up front from `LUMP_SHADERS` in `RE_LoadWorldMap`,
  plus `R_LoadWolfETExternalLightmaps` and gamestate `CS_MODELS`/`CS_SOUNDS`
  before `CL_InitCGame`. Run pk3 decompression, image/audio decoding,
  resampling, CPU mipmapping and pixel-stat calculation across worker threads,
  feeding finished payloads to the owning thread for batched GPU and OpenAL
  uploads. Acceptance: identical rendered frames and audio buffers with
  threading on vs. off across `glx` and `vk` (RT on and off), zero leaks over
  repeated map cycles, and measured speedup on high-res PBR and voice-heavy
  maps.
- [ ] **LOAD-07 — P2, implementation: parallel map geometry, collision patches and off-frame-1 Vulkan RT world build.**
  Built on `LOAD-04` and `LOAD-05`: parallelize `CMod_LoadPatches`
  (`CM_GeneratePatchCollide`), visual Bezier subdivision (`ParseMesh` /
  `R_SubdividePatchToGrid`), per-LOD-group patch stitching and independent
  `R_MOHAABuildWorld` stages (terrain, static model posing, `R_MOHAAGridPoint`
  light-grid baking). Move Vulkan RT world construction (`RT_BuildWorld`) from
  frame 1 into map load, parallelizing `RT_ExtractWorld`, compute SAH BVH
  construction (`RT_BvhAppend` across world partitions and top-of-tree
  subtrees), `RT_BuildLightGrid` (per-cell 27-point cluster walks + PVS +
  sorting compacted via prefix sum) and `RT_MapPrimitiveLights`, overlapped
  with GPU BLAS builds (`RT_BuildWorldBlases`). Acceptance: zero `r_rt_mode 0`
  overhead, identical collision traces and BVH/light-grid outputs vs.
  single-threaded fallback, elimination of frame-1 RT build hitch and measured
  multi-core speedup on large maps.
- [ ] **LOAD-08 — P2, implementation: cross-map asset retention, DDS/KTX2 compressed textures and >2048 texture support.**
  Retain the parsed `.shader`/`.shaderx` text index (`ScanAndLoadShaderFiles`)
  across map loads while `fs_searchpaths` and pure state are unchanged. Add
  budgeted generational/LRU GPU texture retention across `CL_FlushMemory` /
  `RE_Shutdown(REF_KEEP_CONTEXT)` and extend `DecodedImageCache` beyond JPEG
  with hashed keys and strict invalidation on filesystem/pure/video restarts.
  Add DDS/KTX2 (BC7, BC5 normal maps, BC4, BC1/BC3 with pre-baked mipmaps)
  loading to both `glx` and `vk`, lift the hardcoded `MAX_TEXTURE_SIZE = 2048`
  limit (`tr_local.h` / `ResampleTexture`) to GPU capability limits, remove
  extra host copies in `generate_image_upload_data` and evaluate GPU mipmap
  generation (`vkCmdBlitImage` / `glGenerateMipmap`) where color-space and
  normal-map contracts permit. Acceptance: strict pure/override invalidation
  tests, malformed DDS/KTX2 fuzz coverage, VRAM/RSS bounds over multi-map
  tours and measured warm-load and 4K-PBR speedups.
- [ ] **LOAD-09 — P2, implementation: parallel cold Vulkan pipeline warming and GLX shader caching.**
  Parallelize cold `vk_warm_pipelines` (`code/renderervk/vk.c`) across worker
  threads using per-thread `VkPipelineCache` objects merged into the persisted
  `cache/vkpc_*.bin` via `vkMergePipelineCaches`. In `RT_EnsurePipelines`
  (`rt_backend.c`), use `VK_KHR_deferred_host_operations` where available for
  `vkCreateRayTracingPipelinesKHR` and batch the 4 RT compute pipelines into
  one `vkCreateComputePipelines` call. In `GLX_Material_PrecachePrograms`
  (`code/rendererglx/glx_material.cpp`), adopt `GL_ARB_parallel_shader_compile`
  and `GL_ARB_get_program_binary` disk caching with driver/version validation
  and clean fallback when unsupported. Acceptance: clean cold and warm startup
  measurements on `glx` and `vk` (including RT), corrupt-cache fallback tests
  and zero Vulkan validation errors.
