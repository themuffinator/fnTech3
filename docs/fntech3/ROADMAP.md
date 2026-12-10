# fnTech3 roadmap

Planned engine-wide engineering work for fnTech3.

This document tracks **planned work and design sequencing**, not completed
features or compatibility sign-off. Runtime gate status and observed evidence
for all sixteen game profiles live in the
[compatibility ledger](COMPATIBILITY.md), path-tracing feature parity is
tracked in [RTX_Q2RTX_PARITY.md](RTX_Q2RTX_PARITY.md), and every change must
keep the invariants and non-regression rules in
[AGENTS.md](../../AGENTS.md).

---

## Loading performance and parallelization

**Goal:** Substantially reduce startup, level-load, and consecutive map-change
times across all sixteen profiles and both renderers (`glx`, `vk` and `vk`
path tracing), with specific focus on **high-resolution / PBR texture packs**
and **large, complex maps**.

### Observed baseline bottlenecks

Source inspection as of 2026-12-10 shows that map and asset loading is
effectively **single-threaded** (background threads exist only for launcher
installation scanning, Steam avatar fetching, and the audio output mixer). The
main bottlenecks multiply on high-res/PBR packs and geometry-heavy levels:

1. **Per-texture Vulkan CPU-GPU sync stalls:** `USE_UPLOAD_QUEUE` is disabled
   in [`code/renderervk/vk.h`](../../code/renderervk/vk.h). Every call to
   `vk_upload_image_data` in [`code/renderervk/vk.c`](../../code/renderervk/vk.c)
   submits a one-off command buffer and immediately blocks on
   `vkWaitForFences` inside `end_command_buffer`.
   - With PBR packs (`_nh`/`_n`, `_rmo`/`_orm`/`_specGloss`,
     `_emissive`/`_luma`), a single map can trigger 1,000+ upload stalls.
   - `R_LoadMergedLightmaps` in
     [`code/renderervk/tr_bsp.c`](../../code/renderervk/tr_bsp.c) submits a
     synchronous zero-fill upload for the atlas and then another synchronous
     upload per 128x128 lightmap tile instead of assembling the atlas in CPU
     memory and uploading once.
   - `RT_BuildWorld` in
     [`code/renderervk/rt/rt_backend.c`](../../code/renderervk/rt/rt_backend.c)
     issues 5-7 separate synchronous `RT_CreateStatic` buffer uploads with fence
     waits.
2. **Serial asset decode, resampling, and CPU mipmapping:**
   `RE_LoadWorldMap` already has every world shader name in `LUMP_SHADERS`,
   yet loads shaders, textures, and PBR companion maps one by one during
   `R_LoadSurfaces`. Neither `glx` (`code/renderer/tr_image.c`) nor `vk`
   (`code/renderervk/tr_image.c`) generates mipmaps on the GPU, and Vulkan's
   `generate_image_upload_data` copies images through multiple intermediate
   buffers (`resampled_buffer` -> `scaled_buffer` -> `upload_data->buffer` ->
   `staging_buffer`).
3. **Redundant full-resolution image re-decoding:** `R_ImageAverageColor`
   (`tr_image.c`, called by shader parsing and `R_RtResolveEmitColor`) and
   `R_ImageSums` (`tr_image.c`, called by `RT_ImageAverage` and
   `RT_ImageBright` in
   [`code/renderervk/rt/rt_material.c`](../../code/renderervk/rt/rt_material.c))
   re-read and re-decode already-loaded images from disk/pk3 just to compute
   average or bright-texel values -- up to 2-3 full decodes per light/emissive
   texture.
4. **High-res PNG decode cost, 2048 cap, and lack of compressed GPU formats:**
   - PBR packs are overwhelmingly PNG.
     [`code/renderercommon/tr_image_png.c`](../../code/renderercommon/tr_image_png.c)
     runs a scalar decoder with `switch (FilterType)` inside the inner
     per-byte `UnfilterImage` loop, a per-pixel `ConvertPixel` switch in
     `DecodeImageNonInterlaced`, and an extra IDAT copy before `uncompress()`.
   - `MAX_TEXTURE_SIZE` is hardcoded to `2048` in
     [`code/renderer/tr_local.h`](../../code/renderer/tr_local.h) and
     [`code/renderervk/tr_local.h`](../../code/renderervk/tr_local.h), so 4K
     packs pay full 4K decode cost only to run single-threaded
     `ResampleTexture` down to 2048.
   - `imageLoaders[]` supports only interchange formats
     (`png`/`tga`/`jpg`/`pcx`/`bmp`/`wal`/`ftx`), with no pre-compressed GPU
     formats (DDS/KTX2 BCn with pre-baked mipmaps).
5. **Companion-map missing-file syscall storms:** `R_RtFindMaterialMaps` in
   [`code/renderervk/tr_shader.c`](../../code/renderervk/tr_shader.c) probes up
   to 11 companion suffixes across 7-8 extensions in `R_LoadImage` (up to ~77
   failed `FS_ReadFile` calls per texture on first visit). Each miss in
   `FS_FOpenFileRead` ([`code/qcommon/files.c`](../../code/qcommon/files.c))
   issues `Sys_FOpen` OS syscalls against every loose directory in
   `fs_searchpaths`.
6. **Full asset teardown on every map change:** `CL_FlushMemory` ->
   `re.Shutdown(REF_KEEP_CONTEXT)` -> `R_DeleteTextures`
   ([`code/client/cl_main.cpp`](../../code/client/cl_main.cpp),
   [`code/renderervk/tr_init.c`](../../code/renderervk/tr_init.c)) drops every
   GPU texture and re-runs `ScanAndLoadShaderFiles` across all `.shader` /
   `.shaderx` scripts on every level transition.
   [`code/client/DecodedImageCache.h`](../../code/client/DecodedImageCache.h)
   ([`code/client/cl_jpeg.cpp`](../../code/client/cl_jpeg.cpp)) caches only
   JPEGs (192-256 MiB / 512 entries, linear list scan), leaving high-res PNG
   and TGA PBR textures uncached between maps.
7. **Lazy frame-1 serial Vulkan RT world construction:** `RT_BuildWorld` runs
   lazily on the first rendered frame rather than during map load, executing
   `RT_ExtractWorld`, `RT_PartitionTriangles`, up to 4 serial single-threaded
   CPU SAH BVH builds in `RT_BvhAppend`
   ([`code/renderervk/rt/rt_bvh.c`](../../code/renderervk/rt/rt_bvh.c)), the
   serial 3D `RT_BuildLightGrid` loop (27 `RT_PointCluster` BSP walks + PVS +
   sorting per cell in
   [`code/renderervk/rt/rt_lights.c`](../../code/renderervk/rt/rt_lights.c)),
   and `RT_MapPrimitiveLights` sequentially.
8. **$O(S^2)$ Bezier patch stitching and serial collision patches:**
   `R_StitchAllPatches` and `R_FixSharedVertexLodError` in `tr_bsp.c` scan all
   `s_worldData.numsurfaces` (not just `SF_GRID` surfaces) in nested loops
   with repeat passes. `CMod_LoadPatches`
   ([`code/qcommon/cm_load.c`](../../code/qcommon/cm_load.c)) runs
   `CM_GeneratePatchCollide` serially using static scratch in `cm_patch.c`.
9. **Duplicate BSP I/O and format translation on local play:** `SV_SpawnServer`
   (`CM_LoadMap`) and the client (`RE_LoadWorldMap`) independently read the
   `.bsp`, verify CRC32, and translate non-IBSP-46 formats (`RBSP`, `FAKK`,
   `MOHAA`, `Q3Test`, `IHV`) twice. In Medal of Honor, `R_MOHAABuildWorld`
   ([`code/renderercommon/tr_mohaa_world.c`](../../code/renderercommon/tr_mohaa_world.c))
   also builds terrain, static model poses, decals, and the 3D light grid on a
   single thread.
10. **Serial pipeline/shader compilation and audio decoding:**
    - `vk_warm_pipelines` (`code/renderervk/vk.c`) creates graphics pipelines
      one at a time on cold caches; `RT_EnsurePipelines` (`rt_backend.c`) runs
      synchronously on frame 1 without `VK_KHR_deferred_host_operations` and
      creates its 4 compute pipelines in 4 separate calls.
    - `GLX_Material_PrecachePrograms`
      ([`code/rendererglx/glx_material.cpp`](../../code/rendererglx/glx_material.cpp))
      compiles dozens of GLSL variants synchronously with no
      `GL_ARB_parallel_shader_compile` and no `GL_ARB_get_program_binary` disk
      cache.
    - `AudioSystem::RegisterSound` / `SoundSample::EnsureLoaded`
      ([`code/client/audio/openal/AudioSystemBackend.inl`](../../code/client/audio/openal/AudioSystemBackend.inl),
      [`code/client/audio/openal/AudioSystemWorld.inl`](../../code/client/audio/openal/AudioSystemWorld.inl))
      decodes and converts every WAV/OGG/MP3 synchronously one at a time.

### Architectural constraints to preserve

Any parallelization or caching work must preserve fnTech3's invariants:

- **Single-threaded engine allocators:** `Hunk_Alloc`,
  `Hunk_AllocateTempMemory` (LIFO stack), and `Z_Malloc`
  ([`code/qcommon/common.c`](../../code/qcommon/common.c)) are not
  thread-safe. Worker threads must use standard heap / thread-local scratch
  and commit final engine objects on the main thread.
- **Single-threaded VFS handles:** `FS_ReadFile` (`code/qcommon/files.c`)
  mutates shared `pack_t::handle` (`unz_s`), global `fsh[]`, and temp hunk
  memory. Parallel pak decompression requires a read-only parallel reader
  built over an immutable searchpath snapshot (respecting `FS_PakIsPure`,
  override order, and profile-specific lookup rules such as Ritual's
  `.ftx`-before-`.tga`), using per-worker file handles / offset reads and
  thread-local `z_stream` instances.
- **Static scratch in loaders:** `R_LoadImage` (`static char localName`),
  `va()`, and `cm_patch.c` static buffers must be replaced with stack or
  per-worker state before running off-thread.
- **GPU context affinity:** OpenGL calls stay on the main context thread while
  workers perform I/O, decompression, decoding, resampling, mipmapping, and
  pixel stats. Vulkan uploads should batch through a ring staging uploader
  (keeping `allocate_and_bind_image_memory` serialized or explicitly locked).
- **Determinism and module ABIs:** Retail QVMs and native game/cgame DLLs
  cannot be modified; optimizations stay strictly behind engine boundaries
  without altering module ABIs, pure checksums, asset precedence, or demo
  determinism.

### Implementation phases

#### Phase 0: Baseline timing instrumentation
- [ ] Add optional load-stage timing breakdown (filesystem/pk3 read, image
      decode, mipmap/resample, GPU upload, shader parsing, BSP/patch/VBO
      build, RT BVH/BLAS/light-grid build, pipeline warm, audio decode) behind
      a developer diagnostic cvar or existing profiling log.
- [ ] Capture repeatable before/after timings on isolated writable homes
      (`.tmp/`) against read-only retail installations for:
      1. A high-resolution PBR test case (e.g., `q3dm1` with the 4x PBR pack
         in `vk` with `r_rt_mode 1` and `r_rt_mode 0`).
      2. Large / geometry-heavy maps across profiles (e.g., WolfET with
         external lightmaps, MOHAA terrain/static models, JKA/Q3 patch-heavy
         maps).

#### Phase 1: Low-risk serial and algorithmic wins (no threading required)
- [ ] **Batched Vulkan staging uploads:** Replace per-image `vkQueueSubmit` +
      `vkWaitForFences` stalls in `vk_upload_image_data` with a multi-buffered
      ring staging uploader (revisiting `USE_UPLOAD_QUEUE` cleanly), assemble
      merged lightmap atlases in CPU memory before a single upload in
      `R_LoadMergedLightmaps`, and batch `RT_BuildWorld`'s static buffer
      uploads into one transfer submission.
- [ ] **Eliminate redundant image re-decodes:** Compute and cache average RGBA
      (and bright-texel stats where needed) on `image_t` during initial image
      load so `R_ImageAverageColor`, `RT_ImageAverage`, and `RT_ImageBright`
      never re-read or re-decode already-loaded images from disk.
- [ ] **Fix $O(S^2)$ Bezier patch stitching and LOD propagation:** Collect
      `SF_GRID` surfaces into a dedicated list bucketed by
      `(lodOrigin, lodRadius)` / overlapping bounds in `R_StitchAllPatches`
      and `R_FixSharedVertexLodError` in both `code/renderer/tr_bsp.c` and
      `code/renderervk/tr_bsp.c`.
- [ ] **Index asset filenames for O(1) miss rejection:** Build an in-memory
      file/extension index per searchpath refresh so `R_RtFindMaterialMaps`
      companion probes and `R_LoadImage` extension fallbacks avoid OS
      `Sys_FOpen` syscalls on missing files while preserving pure/override and
      profile precedence.
- [ ] **Accelerate PNG decoding:** Optimize
      `code/renderercommon/tr_image_png.c` (hoist filter-type and pixel-format
      switches out of inner loops, remove redundant IDAT copy) or evaluate a
      GPLv2-compatible SIMD-capable PNG decoder / `zlib-ng` backend.
- [ ] **Avoid double BSP read and format translation on local play:** Reuse
      the read/translated BSP payload between `CM_LoadMap` and
      `RE_LoadWorldMap` when loading the same map locally.

#### Phase 2: Shared worker pool and parallel loading pipelines
- [ ] **Engine worker thread pool + thread-safe read-only pak/file reader:**
      Add a bounded, portable (Windows/Linux/macOS) worker pool and read-only
      parallel pak reader (per-worker handles + `z_stream` + CRC32
      verification) with zero contention on `Hunk_*`/`Z_*`.
- [ ] **Parallel world texture & PBR material pipeline:** Prefetch shader
      image names from `LUMP_SHADERS` (including RT PBR companion maps) before
      surface loading, decode + resample + generate mipmaps + compute pixel
      stats in parallel on workers, and stream finished mip pyramids into
      batched GPU uploads on the main thread. Apply the same pattern to
      `R_LoadWolfETExternalLightmaps` and gamestate `CS_MODELS` precaching
      before `CL_InitCGame`.
- [ ] **Parallel Vulkan RT world build (and move off frame 1):**
      - Parallelize compute-backend SAH BVH builds (`RT_BvhAppend`) across
        world partitions and top-of-tree subtrees.
      - Parallelize `RT_BuildLightGrid` across 3D cells (with per-thread
        output buffers compacted via prefix sum) plus `RT_ExtractWorld` and
        `RT_MapPrimitiveLights`.
      - Overlap CPU light-grid/BVH work with GPU BLAS builds
        (`RT_BuildWorldBlases`) and trigger world build during map load rather
        than stalling frame 1.
- [ ] **Parallel map geometry & collision construction:**
      - Make `cm_patch.c` scratch thread-local and parallelize
        `CM_GeneratePatchCollide` in `CMod_LoadPatches`.
      - Parallelize visual Bezier subdivision (`ParseMesh` /
        `R_SubdividePatchToGrid`) and per-LOD-group patch stitching.
      - Parallelize independent passes in `R_MOHAABuildWorld` (terrain,
        static model posing, and `R_MOHAAGridPoint` light-grid baking).
- [ ] **Parallel audio precaching:** Pre-decode `CS_SOUNDS` entries on worker
      threads (WAV/OGG/MP3 decode + PCM16 conversion/downmix) before or
      overlapped with map/texture loading, committing OpenAL buffers on the
      audio-owning thread.

#### Phase 3: Cross-map persistence, GPU texture formats, and pipeline compilation
- [ ] **Cross-map asset persistence:**
      - Retain the parsed `.shader`/`.shaderx` text index
        (`ScanAndLoadShaderFiles`) across map loads while `fs_searchpaths` and
        pure state are unchanged.
      - Introduce generational/LRU GPU texture retention across
        `CL_FlushMemory` / `RE_Shutdown(REF_KEEP_CONTEXT)` (or extend
        `DecodedImageCache` to PNG/TGA with hashed lookup and configurable
        memory budget) so shared weapons, HUD, player models, and PBR packs
        are not decoded from scratch on every map transition.
- [ ] **Pre-compressed GPU texture formats & >2048 texture cap:**
      - Add DDS / KTX2 loader support (BC7, BC5 normal maps, BC4, BC1/BC3 with
        pre-baked mipmaps) for both `glx` and `vk` to eliminate decode/mip
        overhead and cut VRAM/upload bandwidth 4-8x.
      - Lift the hardcoded `MAX_TEXTURE_SIZE = 2048` limit (replacing the
        fixed-size stack arrays in `ResampleTexture`) so 4K packs upload
        directly when GPU limits permit rather than decoding 4K only to
        CPU-downsample.
      - Evaluate GPU mipmap generation (`vkCmdBlitImage` / `glGenerateMipmap`)
        where color-space and normal-map filtering contracts permit, and remove
        extra host copies in `generate_image_upload_data`.
- [ ] **Parallel cold pipeline and GLSL shader compilation:**
      - Batch and parallelize `vk_warm_pipelines` across worker threads using
        per-thread `VkPipelineCache` objects merged via `vkMergePipelineCaches`.
      - Use `VK_KHR_deferred_host_operations` for `vkCreateRayTracingPipelinesKHR`
        and batch the 4 RT compute pipelines into one `vkCreateComputePipelines`
        call in `RT_EnsurePipelines`.
      - Adopt `GL_ARB_parallel_shader_compile` and `GL_ARB_get_program_binary`
        disk caching in `GLX_Material_PrecachePrograms`.

### Verification and non-regression gates

Each phase lands in small, independently verifiable slices and must pass:

1. Clean Windows x86 and Linux builds (including `-Dvulkan-rt=true` and
   `-Dvulkan-rt=false`) plus the full automated test suite.
2. Malformed-input, pure-pak enforcement, path-containment, and asset
   precedence checks (including Ritual `.ftx` vs. `.tga`, WolfET external
   lightmaps, and PBR companion collision safety).
3. Runtime validation (Vulkan validation layers where applicable, engine
   `screenshot` output parity, and demo replay determinism) with before/after
   measured load timings recorded in a dated record under `docs/fntech3/`.
