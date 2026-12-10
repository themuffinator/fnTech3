# Compatibility Gap Resolutions and Vulkan RT Dynamic-Geometry CPU Optimization Record

- **Date:** 2026-12-10
- **Companion data:** [`2026-12-10-compat-gaps-and-rt-cpu-opt.json`](2026-12-10-compat-gaps-and-rt-cpu-opt.json)
- **Baseline commit at start:** `94ec8326b987c0f91c6bafb3b8a1b1f099714e32` (parent on `main`: `e44388f05305c5a8c6eab02e8a7ae3407e172e32`)
- **Host / GPU / Compiler:** Windows 11 x64 host, Win32 x86 target (`meson/build/win32-dev`), MSVC 19.44 (`/W4 /WX`, `strict-warnings=true`), NVIDIA GeForce RTX 4060 Laptop GPU
- **Test binaries (rebuilt in place):**
  - `meson/build/win32-dev/fntech3.exe` (`15,702,016` B, SHA-256 `c49f31bee0c0e39ed8bd281c421fa4d3f53e3e1f7bbfa309818d081aa653b6ef`)
  - `meson/build/win32-dev/fnql_glx_x86.dll` (`2,766,336` B, SHA-256 `f5a92815a9d2406b39b3c7a019be58039265e8214fd3c7cd9dc6e451d2f06efa`)
  - `meson/build/win32-dev/fnql_vk_x86.dll` (`4,196,352` B, SHA-256 `040c1ca3fc196c06c613693123adb0fa83c2a622a25c7313b9ccc11abe0813fc`)
- **Gate status:** **No compatibility gate closes** from this round; this record narrows open compatibility items across `rtcw-sp`, `rtcw-mp`, `ql`, `jka-mp`, and shared GLx/Vulkan/RT paths and accelerates the Vulkan RT dynamic-geometry CPU pipeline.

## Summary of Changes

### 1. Portal-Sky and Post-Process View-Guard Parity (GLx & Vulkan)

- **Observed defect:** A full-screen skybox portal scene (`skyboxPortalScene`, used by RTCW `forest`, Jedi Academy `mp/duel6`, and similar maps) renders before the primary world view. Without excluding `skyboxPortalScene` (and non-primary portal/stereo/sub-viewport views) from full-target post-processing, global fog, world cel outline, underwater view, motion blur, and depth-fade/liquid snapshots could either consume the frame's pass on the skybox portal or sample skybox portal depth in place of primary world depth.
- **Resolution:** Guarded `skyboxPortalScene` alongside portal, stereo, viewport, and once-per-frame checks across both renderers:
  - OpenGL (`code/renderer/tr_local.h`, `tr_scene.c`, `tr_backend.c`, `tr_arb.c`): propagated `skyboxPortalScene`, added `RB_IsPrimaryFullView()`-equivalent guards to `FBO_DrawWorldCelOutline()`, `FBO_DrawGlobalFog()`, `FBO_DrawUnderwater()`, `FBO_MotionBlur()`, liquid snapshot, and entity refraction view activation.
  - Vulkan (`code/renderervk/tr_backend.c`, `vk.c`): added `!backEnd.refdef.skyboxPortalScene` to `RB_IsPrimaryFullView()`, routed `RB_DrawSurfs()`'s depth-fade request through `RB_IsPrimaryFullView()`, and guarded `vk_draw_world_cel_outline()`, `vk_draw_global_fog()` (including `lastFogFrame` and `fog->density <= 0.0f`), `vk_motion_blur()`, and `vk_draw_underwater()`.
- **Evidence:** `tests/rtx_global_fog_view_tests.py`, `tests/global_fog_source_tests.py`, `tests/underwater_view_source_tests.py`, `tests/renderer_port_safety_tests.py`, and `tests/jka_sky_portal_tests.py` pass. Live RTCW SP `forest` captures with `r_globalFog 1` and `r_celShading 1` match across GLx and Vulkan (`forest_fog_cel.png`), and `forest` global fog metrics match across GLx, Vulkan MSAA 0/4, and Vulkan RT.

### 2. Jedi Academy `jka-mp` Disintegration, `RDF_NOFOG`, Client Import 324, and `"_off"` Trimming

- **Observed retail facts (`jamp.exe` 1.01, read-only install at `E:\Games\Jedi Academy`):**
  - `RF_DISINTEGRATE1` (`0x10000`) and `RF_DISINTEGRATE2` (`0x20000`) with `endTime` at offset `176` of `fntech3_jka_mp_refEntity_t` drive entity disintegration over a 2,000 ms window (alpha/colour override and `GLS_JEDI_ATEST_GE_C0` state under `RF_DISINTEGRATE1`; vertex normal-offset deform and colour override under `RF_DISINTEGRATE2`).
  - `RDF_NOFOG` (`0x40`) suppresses fog on that `refdef` scene without altering other profiles' `RDF_*` flags.
  - Client-game Ghoul2 import 324 (`CG_G2_GETSURFACERENDERSTATUS`) queries surface render flags on a client-side Ghoul2 instance, and the client loader strips trailing `"_off"` suffixes from mesh surface names (unlike the dedicated server loader, which keeps them verbatim per `2026-10-22-jka-g2-surfaces.md`).
- **Resolution:**
  - Extended `code/renderercommon/tr_types.h`, `code/compat/jka_render_adapter.hpp`, and `code/renderercommon/tr_jka_entity.h` to marshal `RF_DISINTEGRATE1`, `RF_DISINTEGRATE2`, `endTime`, and `RDF_NOFOG` through engine-owned `trRefEntity_t.e.jka` / `refdef_t` fields (keeping external module POD layouts frozen).
  - Wired both `code/renderer/` and `code/renderervk/` (`tr_local.h`, `tr_scene.c`, `tr_main.c`, `tr_backend.c`, `tr_shade.c`) for disintegration colour/state/pipeline overrides, `tess.needsNormal` under `RF_DISINTEGRATE2`, and `RDF_NOFOG` fog suppression, while keeping Elite Force forced-alpha precedence intact.
  - Routed disintegrating entities (`disintegrate1 || disintegrate2`) to raster fallback in Vulkan RT (`code/renderervk/rt/rt_backend.c`, `RT_EntityClass()`), matching `RF_FORCE_ENT_ALPHA` and `RF_RGB_TINT`.
  - Served client-game import 324 (`CG_G2_GETSURFACERENDERSTATUS`) and client `"_off"` surface-name trimming in `code/client/client_jka_cgame_ghoul2.hpp`.
- **Evidence:** `tests/jka_render_tests.cpp`, `tests/jka_entity_override_tests.py`, `tests/jka_cgame_surface_on_off_tests.py` (2 tests, 22 mutation subtests under x86 VS shell), `tests/jka_entity_refraction_tests.py`, `tests/jka_sky_portal_tests.py`, and `tests/stvef_forced_alpha_tests.py` pass. Live `jka-mp` probes on `mp/ffa1` (GLx & Vulkan) and `mp/duel6` (Vulkan, sky portal) spawn in-game with `0` console errors and verified `screenshotPNG` captures.

### 3. Quake Live Host-Font Temp-Hunk Lifetime Fix and RTCW Top-Down TGA Parity

- **Observed defects:**
  - `code/renderercommon/tr_font_stash.c` held `FS_ReadFile()` temp-hunk buffers open across the font lifetime and released them out of LIFO order during shutdown, producing 6 `Hunk_FreeTempMemory: not the final block` warnings on retail Quake Live (`campgrounds ca`) and risking post-`Hunk_Clear` use-after-free.
  - `code/renderercommon/tr_image_tga.c` emitted 6 spurious `TGA file header declares top-down image, ignoring` warnings on retail RTCW MP (`mp_village`) despite retail `WolfSP.exe` (`0x456c0e`) and `WolfMP.exe` (`0x46a55e`) silently ignoring the top-down descriptor bit just like `wolfet`.
- **Resolution:**
  - Copied `FS_ReadFile()` font bytes into an `ri.Malloc()` buffer in `tr_font_stash.c` and called `ri.FS_FreeFile()` immediately, freeing the heap copy on font teardown.
  - Extended the top-down TGA warning suppression in `tr_image_tga.c` to `COM_GAME_RTCW_SP` and `COM_GAME_RTCW_MP` alongside `COM_GAME_WOLFET` (leaving Q3, QL, JKA, and other profiles unchanged).
- **Evidence:** `tests/ql_font_source_tests.py`, `tests/host_font_profile_tests.py`, and `tests/jka_tga_origin_tests.py` pass. Live retail probes:
  - `ql` (`campgrounds ca`, clean shutdown): `Hunk_FreeTempMemory` warnings **`6 -> 0`**, FontStash HUD verified in `campgrounds.png`.
  - `rtcw-mp` (`mp_village`): top-down TGA warnings **`6 -> 0`**.

### 4. Vulkan RT Dynamic-Geometry CPU Pipeline Optimizations

- **Hot-path changes (semantics-preserving, strictly inside `code/renderervk/rt/` and `code/renderercommon/tr_mohaa_skin_cache.h`):**
  1. `code/renderervk/rt/rt_vulkan.c`: split `vk_rt_cpu_geometry_reserve()` into an `ID_INLINE` 2-comparison fast-path with out-of-line `vk_rt_cpu_geometry_grow()`; hoisted per-entity `axis`/`origin`/`nonNormalizedAxes` in `vk_rt_transform_geometry_range()`.
  2. `code/renderercommon/tr_mohaa_skin_cache.h`: added `Com_Memcpy` index fast-path when `baseVertex == 0` in `R_MOHAASkinCacheCopy()` and `R_MOHAASkinCacheKeep()`.
  3. `code/renderervk/rt/rt_material.c`: cached material `flags` inside the compact 16-byte `rtMaterialInfo_t` (for both slot 0 and dynamic slots) and marked `RT_MaterialOwner()`, `RT_MaterialMasked()`, and `RT_MaterialFlags()` `ID_INLINE`.
  4. `code/renderervk/rt/rt_backend.c`: pre-resolved a 256-entry stack material LUT (`localMap[256]`) in `RT_RemapMaterials()`; replaced serial 64-bit x86 `__allmul` hashing in `RT_MotionRecord()` with a 4-lane 32-bit FNV-1a mixer; wrote 3-`uint32_t` triangles directly in `RT_PartitionTriangles()`; separated pure streaming write-combining (WC) stores to `frame->previous.mapped` from write-back (WB) RAM copies to `current->positions` in `RT_WritePreviousPositions()` so GPU-mapped WC memory is written in a single contiguous pass; added a `Com_Memcpy` vertex-index fast-path in `RT_RecordSceneBuild()` when `vertexBase[c] == 0`.
  5. `code/renderervk/rt/rt_bvh.c`: added bit-level IEEE-754 finiteness check `RT_BvhVec3Finite()`; added an all-3-axes-active branchless fast-path `RT_BvhBestSplitAllAxes()`; refactored `RT_BvhRefit()` to accumulate into non-aliasing stack `bmin[3]`/`bmax[3]` one axis at a time to eliminate 32-bit x86 XMM register spills (which initially caused a +14.4% regression when 15 floats were kept live simultaneously across 8 XMM registers).

## Architecture Invariant 11 Adoption Notes

- **FnQ3/FnQL systems adopted:** GLx and Vulkan post-process global fog, world cel outline, underwater absorption, temporal motion blur, depth-fade/liquid snapshots, FontStash host typography, unified GLx/Vulkan stage iterators, and the unified Vulkan RT path tracer.
- **Profile adaptations vs. raster fallback:** Jedi Academy `RF_DISINTEGRATE1`/`2`, `RDF_NOFOG`, and client Ghoul2 surface overrides adapt into fnTech3's shared entity/view/stage pipeline rather than duplicating a retail renderer. In Vulkan RT path tracing, disintegrating entities (`disintegrate1 || disintegrate2`) fall back to raster just as `RF_FORCE_ENT_ALPHA` and `RF_RGB_TINT` do because per-stage alpha-test/normal-deform disintegration is raster-composited over the traced scene.
- **Retail-exact / fallback options preserved:** `r_globalFog 0`, `r_celShading 0`, `r_underwater 0`, `r_motionBlur 0`, and `r_rt_mode 0` remain explicitly selectable; non-RTCW/ET profiles retain the top-down TGA warning.

## Performance & Verification Results

### 1. Clock-Invariant MSVC x86 `/O2` A/B Microbenchmark

Three interleaved baseline-vs-candidate rounds on 45,000 triangles / 60,000 vertices / 200 entities (eliminating laptop GPU/CPU boost drift):

| Stage | Baseline (ms) | Candidate (ms) | Delta |
| --- | ---: | ---: | ---: |
| `addMs` (CPU geometry reserve + transform) | 0.622 | **0.395** | **-36.5%** |
| `remapMs` (material LUT remap) | 0.215 | **0.202** | **-6.0%** |
| `motionRecMs` (4-lane 32-bit FNV-1a motion hash) | 0.708 | **0.147** | **-79.2%** |
| `partMs` (triangle partitioning) | 0.302 | 0.325 | +7.4% (+0.023 ms) |
| `prevPosMs` (single-pass WC `previous.mapped`) | 0.384 | **0.273** | **-28.9%** |
| `bvhRefitMs` (axis-at-a-time x86-spill-free refit) | 1.234 | **0.680** | **-44.8%** |
| `bvhBuildMs` (SAH BVH build) | 15.149 | **14.710** | **-2.9%** |
| **`steadyFrameMs` total** | **3.431** | **2.081** | **-39.3%** |

### 2. Live Windowed Vulkan RT Compute Benchmarks (`meson/build/win32-dev/fntech3.exe`)

| Scene (Profile, Resolution) | Metric | Baseline (ms) | After (ms) | Delta |
| --- | --- | ---: | ---: | ---: |
| Q3 `four` (`q3`, 960×540, 4 steady windows; matched GPU trace `15.05` vs `15.07 ms`) | `cpu` steady median | 1.890 | **0.955** | **-49.5%** |
| Q3 `four` | `cpu` steady mean / min | 1.843 / 1.350 | **1.048 / 0.700** | **-43.1% / -48.1%** |
| MOHAA `m1l1` (`mohaa`, 1280×720, ~44k dynamic tris, 23 steady windows) | `cpu` steady median | 6.890 | **5.270** | **-23.5%** |
| MOHAA `m1l1` | `cpu` steady mean / min | 7.560 / 6.010 | **5.122 / 4.250** | **-32.2% / -29.3%** |
| MOHAA `m1l1` | `extract` steady median / mean | 4.180 / 4.657 | **3.000 / 2.990** | **-28.2% / -35.8%** |
| MOHAA `m1l1` | `scene` steady median / mean | 2.700 / 2.820 | **2.030 / 2.047** | **-24.8% / -27.4%** |

### 3. Live Compatibility Probes (Windowed, Isolated `.agents/temp/` Home Paths)

| Profile / Scene | Renderer | Outcome |
| --- | --- | --- |
| `rtcw-sp` `forest` (`r_globalFog 1`, `r_celShading 1`) | GLx, Vulkan | `exit=0`; pixel-matched cel outline + global fog (`forest_fog_cel.png`), skybox portal guarded |
| `rtcw-sp` `forest` (`r_globalFog 1`) | GLx, Vulkan MSAA 0/4, Vulkan RT | `exit=0`; fog luma/coverage preserved across all 4 modes |
| `rtcw-mp` `mp_village` | GLx | `exit=0`; top-down TGA warnings **`6 -> 0`** |
| `ql` `campgrounds ca` (clean shutdown) | GLx | `exit=0`; `Hunk_FreeTempMemory` warnings **`6 -> 0`**, crisp FontStash HUD (`campgrounds.png`) |
| `jka-mp` `mp/ffa1`, `mp/duel6` (sky portal) | GLx, Vulkan | `exit=0`; `0` console errors; clean 3D/sky-portal captures (`ingame.png`) |

### 4. Automated Test Verification

- **Build:** `meson compile -C meson/build/win32-dev` — MSVC x86 `/W4 /WX`, **0 warnings, 0 errors**.
- **Isolated-commit verification:** Applied ONLY this commit's staged patch onto clean `HEAD` (`e44388f0`) in a detached worktree under `.agents/temp/` and ran all affected unit/source suites (`rtx_global_fog_view_tests.py`, `global_fog_source_tests.py`, `underwater_view_source_tests.py`, `renderer_port_safety_tests.py`, `jka_render_tests.cpp`, `jka_entity_override_tests.py`, `jka_cgame_surface_on_off_tests.py`, `jka_entity_refraction_tests.py`, `jka_sky_portal_tests.py`, `stvef_forced_alpha_tests.py`, `ql_font_source_tests.py`, `host_font_profile_tests.py`, `jka_tga_origin_tests.py`, `rtx_bvh_refit_tests.py`, `rtx_motion_identity_tests.py`, `rtx_renderer_contract_source_tests.py`, `rtx_lightmap_execution_tests.py`, `runtime_mdr_tests.py`, `rtx_raster_feature_parity_source_tests.py`, `rtx_lifecycle_tests.py`, `generate_docs_tests.py`, `player_manual_tests.py`, `changelog_tests.py`) — all passed with 0 regressions.
- **Full Meson suite (`meson test -C meson/build/win32-dev`):** 285 passed, 1 skipped (`fnql_audio_loopback`), 0 failures attributable to this task (6 unrelated failures on the shared workspace came from concurrent uncommitted changes outside this commit's hunks; all 3 renderer tests among them pass on this commit's isolated patch over `HEAD`).
