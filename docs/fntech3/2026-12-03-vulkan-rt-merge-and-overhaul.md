# Vulkan Ray Tracing Merge, Vendor-Neutral Overhaul, Optimization and Quality Record

- **Date:** 2026-12-03
- **Companion data:** [`2026-12-03-vulkan-rt-merge-and-overhaul.json`](2026-12-03-vulkan-rt-merge-and-overhaul.json)
- **Baseline commit:** `e0eb45c7e51677cc139703aa8edf2841e07e4f36`
- **Host / GPU / Driver:** Windows 11, NVIDIA GeForce RTX 4060 Laptop GPU, Vulkan SDK 1.4.313.1 (`glslangValidator`, `spirv-val`)
- **Test binaries:**
  - Win32 shared client: `meson/build/win32-dev/fntech3.exe` + `fnql_vk_x86.dll` (MSVC 19.44, `/W4 /WX`, `strict-warnings=true`)
  - Win32 compile-gate check: `.tmp/meson-vk-nort/fnql_vk_x86.dll` (`-Dvulkan-rt=false`, `/W4 /WX`)
  - Win64 HW RT diagnostic client: `.tmp/meson-q3-rtx-x64/fntech3-q3.exe` + `fnql_vk_x86_64.dll` (`-Dq3-only=true`, `/W4 /WX`, tested with 64-bit `VK_LAYER_KHRONOS_validation`)

## Summary of Architectural Changes

1. **Unified Vulkan renderer (`code/renderervk/`):** Merged `code/rendererrtx/` into `code/renderervk/` (`rt/rt_vulkan.c`, `rt/rt_backend.c`, `rt/rt_bvh.c`, `rt/rt_lights.c`, `rt/rt_material.c`, `tr_mdr_ray_geometry.h`, and RT GLSL/SPIR-V shaders), deleted `code/rendererrtx/`, `code/renderervk/shaders/bin2hex.c`, and MSVC `rendererrtx.*` projects, and reduced the supported renderer set from three modules to two (`glx`, `vk`).
2. **Clean compile-time and runtime gating:**
   - Compile-time gate: `-DUSE_VULKAN_RT` (`-Dvulkan-rt=true` default in Meson, `USE_VULKAN_RT=ON` in CMake, `USE_VULKAN_RT=1` in Makefile). Compiling with `-Dvulkan-rt=false` cleanly excludes all RT code and SPIR-V payloads under `/W4 /WX`, shrinking `fnql_vk_x86.dll` from `4,183,552` bytes (3.99 MiB) to `2,495,488` bytes (2.38 MiB), a **1.61 MiB** reduction.
   - Runtime zero-overhead gate: `r_rt_mode` defaults to `0` (`VK_RT_MODE_DISABLED`). When `0`, `vk_create_device()` skips `vk_query_rt_device_features()` (`needRtProbe == qfalse`), requests no RT extensions (`descriptorIndexing`, `bufferDeviceAddress`, `accelerationStructure`, `rayTracingPipeline`, `rayQuery`), and allocates zero RT images, BVHs, or light grids.
   - Removed the dead `RTX_RT_MODE_RAY_QUERY (1)` stub; `r_rt_mode` is now `0` (off) or `1` (path tracing; legacy `2` clamped to `1`).
3. **Vendor-neutral naming and compatibility:** Renamed `rtx_rt_*` to `r_rt_*`, `rtx_caps_report` to `r_rt_caps_report`, `rtx_debug_vk_validation` to `r_vk_debug_validation`, `rtx_debug_gpu_markers` to `r_vk_debug_markers`, `rtx_debug_framegraph` to `r_vk_debug_framegraph`, and `rtx_debug_resource_lifetime` to `r_vk_debug_lifetime`. Kept `cl_renderer rtx` and `renderer_switch rtx` as deprecated aliases that log a warning, load `vk`, and activate `r_rt_mode 1`. Restored `r_screenshotCaptureMode` parity and retained unified Vulkan's six-face `screenshot ... cubemap` support.

## Architecture Invariant 11 Adoption Notes

- **FnQ3/FnQL systems adopted:** Unified Vulkan's FBO, MSAA depth-fade snapshot, HDR scene-linear pipeline (`gamma.frag` now carries both `cubemapCaptureMode` and `linearToSrgb` / `encodeHdr10Linear`), global fog, submerged view, motion blur, bloom, colour grading, dynamic-light/spot/CSM shadow atlases, FontStash host text, WebUI/advertisement bridge, and `r_screenshotCaptureMode` metadata all apply to the unified `vk` module.
- **Profile features adapted rather than duplicated:** RT world/model extraction, material stage evaluation, companion PBR maps, map-compiler lighting models, animated emitters, liquids, and fog share the single Vulkan renderer instance rather than duplicating a forked Vulkan backend.
- **Explicit retail-exact/fallback options kept:** `r_rt_mode 0` keeps standard Vulkan rasterization; `r_rt_lighting 1`/`2` and `r_rt_liquids 0` remain available for comparison against baked lightmaps and screen-space liquids.

## Bugs Fixed, Optimizations, and Quality Upgrades

### Correctness & Safety Fixes
- Fixed partial-init null dereferences in `code/renderervk/vk.c` (`vk_release_resources()` now guards `vk.descriptor_pool != VK_NULL_HANDLE` and `vk.cmd != NULL`).
- Fixed `enableBufferDeviceAddress` unused-variable warning under `-Dvulkan-rt=false` with `#if defined( USE_VULKAN_RT ) || defined( _DEBUG )`.
- Fixed MD3 normal decoding in `vk_rt_decode_md3_normal()` to match Quake III's 256-period `tr.sinTable` lookup bit-for-bit instead of the off-by-1/255 analytical approximation.
- Fixed IQM load-time validation of `blendIndexes` against `header->num_joints` in `code/renderervk/tr_model_iqm.c`.
- Fixed skybox cubemap sampling on 45-degree diagonals with deterministic tie-breaking.
- Fixed `RT_ClassifyOwner()` so only alpha-tested depth-writing base stages mark a surface as `RT_MF_MASKED` (preventing overlay alpha-test stages from punching holes through opaque bases).
- Fixed normal-map Z reconstruction before `normalScale` amplification plus horizon/view clamping so steep normal maps do not collapse or darken silhouettes.
- Fixed `RT_ParseAllLightEntities()` to grow dynamically via `RT_GrowArray` rather than truncating maps with more than 2,048 entities.
- Fixed histogram equalization in `rt_tonemap.comp` (`curve_pass()`) to normalize by populated bins and smooth the curve at the same rate as exposure, preventing moving-view dark drift and clipping.
- Fixed FMA-safe ray-AABB slab bounds (`(box - orig) * invDir`) in software BVH traversal for large coordinates (`origin ~ 8192`).
- Fixed `_minlight` deferral to `rt_composite.comp` after denoising so single-sample indirect noise cannot bias direct irradiance.

### Performance & Memory Optimizations
- Packed RT intermediate storage from **25 images to 21 images in 1 device-local pool** (`R32_UINT` RGB9E5 reflectance, `RG16_SFLOAT` mean/std moments), cutting 960×540 VRAM from **112.50 MiB to 86.72 MiB (-22.9%)**.
- Removed unused `tangent[4]` from `vkRtPackedVertex_t` (80 B → **64 B, -20%**), updating vertex hashing to cover all 16 words cleanly.
- Replaced O(log N) binary-search global CDF with an **O(1) Vose alias table** (`rtAliasEntry_t`) and flagged only truly overflowing light-grid cells with `RT_GRID_CELL_OVERFLOW`, reducing `four` light-index memory by **-59%** (`1,093,056 → 446,656 B`), `four` overflow cells by **-61%** (`3,905 → 1,518`), `q3dm1` light-index memory by **-52%** (`421,376 → 201,600 B`), and `q3dm1` overflow cells by **-71%** (`438 → 129`).
- Wired inline `VK_KHR_ray_query` for hardware shadow/filter rays in `rt_main.rgen` / `rt_trace_hw.glsl`.
- Skipped per-vertex CPU scene hashing unless both camera and game clock are still (`RT_CameraStillCandidate`), cutting CPU overhead by **-44% to -60%**.

### Visual Quality Upgrades
- Upgraded GGX specular sampling to **bounded GGX VNDF** (Dupuy & Benyoub 2023; Tokuyoshi & Eto 2024) with smooth roughness fade (`0.40..0.75`), hemisphere F0 fallback for rough metals, and energy-conserving specGloss diffuse scaling.
- Added **virtual reflection motion vectors** (`firstHitT`) for specular temporal reprojection and **dual-scale variance-guided à-trous filtering** (3 passes specular, 4 passes direct/indirect).
- Added **shadow-terminator offsetting** on curved/smooth surfaces and **importance-weighted secondary-bounce source selection** (60% local emitters / 25% sun / 15% sky when local lights exist).
- Applied global view fog inside directly visible reflections/refractions (`bounce_radiance`) and hue-preserving radiance clamping (`rt_clamp_radiance`).

## Observed Runtime Evidence (960×540 Windowed, Read-Only Retail Q3 Install)

### Win32 Shared Client (`fnql_vk_x86.dll`, Compute BVH Backend)

| Scene / Metric | Baseline (`fnql_rtx_x86.dll`) | After (`fnql_vk_x86.dll`, `r_rt_mode 1`) | Delta |
| --- | ---: | ---: | ---: |
| RT intermediate image pool VRAM (960×540) | 112.50 MiB (25 images) | **86.72 MiB (21 images, 1 pool)** | **-22.9%** |
| `four` light-index buffer | 1,093,056 B | **446,656 B** | **-59.1%** |
| `four` light-grid overflow cells / omitted entries | 3,905 / 224,879 | **1,518 / 88,075** | **-61.1% / -60.8%** |
| `four` light-grid build time | 67.3 ms | **37.0 ms** | **-45.0%** |
| `four` GPU total (trace + denoise + composite) | 16.09 ms (14.05 + 1.98 + 0.06) | 16.20 ms (13.74 + 2.42 + 0.04) | +0.7% (trace -2.2%) |
| `four` CPU RT time | 3.41–4.48 ms | **1.42–1.65 ms** | **-60%** |
| `four` `camera.png` mean luma / white clip | 85.88 / 0.20% | **74.31 / 0.15%** | Deeper shadows, 0 blowout |
| `q3dm1-pbr` light-index buffer | 421,376 B | **201,600 B** | **-52.2%** |
| `q3dm1-pbr` light-grid overflow cells / omitted entries | 438 / 7,832 | **129 / 1,499** | **-70.5% / -80.9%** |
| `q3dm1-pbr` GPU total (trace + denoise + composite) | 21.63 ms (19.20 + 2.35 + 0.08) | **18.29 ms (15.72 + 2.51 + 0.04)** | **-15.4% (trace -18.1%)** |
| `q3dm1-pbr` CPU RT time | 0.72 ms | **0.40 ms** | **-44.4%** |
| `q3dm1-pbr` `pbr_camera.png` mean luma / white clip | 98.49 / 1.31% | **75.70 / 0.48%** | **2.7× less highlight clipping** |

### Runtime Gating & Alias Matrix (Win32)

- **`raster-mode0` (`+set cl_renderer vk +set r_rt_mode 0`):** Verified `descriptor_indexing=no`, `buffer_device_address=no`, `backend=none`, zero RT images/BVH/light-grid allocations; rendered `raster_default.png`; live `r_rt_mode 1; vid_restart` activated path tracing and rendered `toggled_rt.png`; `exitCode=0`.
- **`alias-rtx` (`+set cl_renderer rtx`):** Logged deprecation warning, loaded `fnql_vk_x86.dll`, activated `r_rt_mode 1` (`nativeDispatch=true`), rendered `alias_still.png`; `exitCode=0`.

### Win64 Hardware RT + Khronos Validation (`fntech3-q3.exe` + `fnql_vk_x86_64.dll`)

- **`x64-hw-four-val` (`r_vk_debug_validation 1`):** `VK_LAYER_KHRONOS_validation` active, `backend=hardware` (`VK_KHR_ray_tracing_pipeline` + inline `VK_KHR_ray_query`), **`validationMessages=0`, `vuids=[]`, `fatal=[]`, `exitCode=0`**.
- **`x64-hw-four`:** GPU `build 0.13 + trace 4.62 + denoise 2.40 + composite 0.04 = 7.20 ms` (~139 FPS), CPU `0.93 ms`, `86.72 MiB`.
- **`x64-hw-q3dm1-pbr`:** GPU `build 0.09 + trace 5.16 + denoise 2.42 + composite 0.05 = 7.72 ms` (~130 FPS), CPU `0.26 ms`, `86.72 MiB`. Visually verified parity with Win32 compute captures.

### Automated Verification

- All 97 shader variants compiled via `code/renderervk/shaders/build_shaders.py --check`; all 13 RT SPIR-V modules passed `spirv-val --target-env vulkan1.2` (`0` errors).
- All 36 `tests/rtx_*_tests.py` suites (including newly added RGB9E5, RG16F, FMA slab, 40k-sample VNDF albedo, tone-mapper curve-speed/empty-bin, skybox diagonal, zero-overhead gating, and `cl_renderer rtx` alias checks) pass.
- All 61 updated cross-renderer tests, `generate_docs_tests.py`, `release_packaging_tests.py` (all 47 fast tests + the 2 updated renderer-allowlist assertions), `glx_runtime_sweep_tests.py` (`test_hdr_screenshot_capture_policy_stays_sdr_by_default`), `player_manual.py` link verification, and all 288 individual `meson test -C meson/build/win32-dev` targets pass.
