# Compatibility Gap Resolutions and Vulkan RT CPU / 32-Bit VA Optimization Record (Round 2)

- **Date:** 2026-12-11
- **Companion data:** [`2026-12-11-compat-gaps-and-rt-cpu-opt-round2.json`](2026-12-11-compat-gaps-and-rt-cpu-opt-round2.json)
- **Baseline commit at start:** `8a4f44b96422ba07f0a043b33adc089246fa5420` (`Reduce hunk, 32-bit VA, and VRAM limits for very large BSP maps`)
- **Host / GPU / Compiler:** Windows 11 x64 host, Win32 x86 target (`meson/build/win32-dev`), MSVC 19.44 (`/W4 /WX`, `strict-warnings=true`), NVIDIA GeForce RTX 4060 Laptop GPU
- **Test binaries (rebuilt in place):**
  - `meson/build/win32-dev/fntech3.exe` (`15,739,392` B, SHA-256 `975a4307c3ac1c75950e90974394ff683e121ffdc680fbdc1fab14fab3cf604b`)
  - `meson/build/win32-dev/fntech3.ded.exe` (`5,957,120` B, SHA-256 `62637968ce79894e69f4963a344fc613128ba47b334d5b6b0b625436815707bb`)
  - `meson/build/win32-dev/fnql_glx_x86.dll` (`2,778,624` B, SHA-256 `e43bfb01748791e8a1c628bc206b4f65c498a249ed64b0f466e22d58cbf9beb1`)
  - `meson/build/win32-dev/fnql_vk_x86.dll` (`4,225,536` B, SHA-256 `59c039cb80404256a5d81cb234323454f42a6330731a2ac0ba33aa44f3b352d5`)
- **Gate status:** **No compatibility gate closes** from this round; this record closes remaining Jedi Academy (`jka-mp`) and Jedi Outcast (`jk2-mp`) `.efx` primitive/curve/flag gaps, repairs eight pre-existing automated regression tests on `main`, resolves 32-bit Win32 virtual-address exhaustion in the Vulkan RT compute world BVH builder on very large maps (MOHAA `m1l1`, 549,248 triangles), and further optimizes the Vulkan RT dynamic-geometry CPU pipeline.

## Summary of Changes

### 1. Jedi Academy (`jka-mp`) and Jedi Outcast (`jk2-mp`) EFX Primitive, Curve, and Surface Gaps

- **Observed retail facts (`jamp.exe` 1.01, read-only install at `E:\Games\Jedi Academy`, and `jk2mp.exe` 1.02a effects corpus at `E:\Games\Jedi Outcast`):**
  - `FX_AddFlash` (`0x411200`), `CFlash::Init` (`0x4056a0`), `CFlash::Update` (`0x405540`), and `CFlash::Draw` (`0x405850`): spawns a camera-facing flash sprite placed `12.0f` units ahead of the view origin along `viewaxis[0]` with `RF_DEPTHHACK`, attenuated by view alignment and line-of-sight trace unless unoccluded; retail clamps the minimum radius to `11.0f`.
  - `CCylinder::Update` (`0x40388c`), `CCylinder::UpdateLength` (`0x403450`), `CCylinder::UpdateSize2` (`0x4035e0`), and `CCylinder::Draw` (`0x403570`): runs full `rgb`, `alpha`, `size`, `size2`, and `length` curves (linear, nonlinear, wave, clamp, random), supports negative `size2` (inverted cone taper), honours `useAlpha`, and evaluates `org2fromTrace` live during draw/update.
  - `CLight::Update` (`0x403f90`): runs full `size` and `rgb` curves; `alpha` curve flags on `Light` are parsed and ignored as in retail.
  - `COrientedParticle::Draw` (`0x4026f0`) and `CLine::Draw` (`0x402af0`): support `setShaderTime` and `depthHack` via entity render flags and shader time rather than bare polygon quads.
- **Resolution:**
  - Added internal engine-owned `RT_JKA_ORIENTED_QUAD` alongside `RT_JKA_LINE` in `code/renderercommon/tr_types.h`, tessellated in `code/renderercommon/tr_jka_surface.h`, and dispatched in both OpenGL (`code/renderer/tr_main.c`) and Vulkan (`code/renderervk/tr_main.c`) without mutating any frozen external module POD.
  - Implemented `Kind::Flash` (completing all 13 of 13 EFX primitive families), full `Cylinder` curve laws (`rgb`, `alpha`, `size`, `size2`, negative `size2`, `length`, `useAlpha`, live `org2fromTrace`), full `Light` curve laws (`size`, `rgb`, plus parsed/ignored `alpha` curve flags), and `OrientedParticle`/`Line` `setShaderTime` + `depthHack` entity routing in `code/compat/jka_effect_play.hpp`, `code/client/client_jka_cgame_effects.hpp`, and `code/client/client_jk2_cgame_effects.hpp`.
  - Unserved controls (`localizedFlash`, `relative`, `Tail` `depthHack`, and chunk-model `Emitter` primitives) continue to refuse explicitly by name.
- **Corpus audit evidence (`.agents/temp/scan_efx.exe` over read-only retail installations):**
  - **Jedi Academy (`E:\Games\Jedi Academy`, 376 retail `.efx` files):** compiled completely **`309 -> 343 / 376` (`91.2%`)**, including `concussion/explosion.efx`. Only 31 chunk-model `Emitter` files and 2 `mp/test_*` files remain refused.
  - **Jedi Outcast (`E:\Games\Jedi Outcast`, 229 retail `.efx` files):** compiled completely **`192 -> 217 / 229` (`94.8%`)** — **100%** of all non-model-emitter effects compile; only 12 chunk-model `Emitter` files remain refused.
- **Automated and live evidence:**
  - Positive and negative coverage updated in `tests/jka_effect_play_tests.py`, `tests/jka_surface_fixture.c`, `tests/jka_line_effect_tests.py`, `tests/jka_spawn_effect_tests.py`, `tests/jka_particle_dynamics_tests.py`, and `tests/jka_tails_physics_tests.py` — all pass under 32-bit x86 Meson.
  - Live windowed `jka-mp` `mp/ffa1` captures on Vulkan (`jka_ffa1_vk_3d.png`, 1280×720, `exit=0`, `0` console errors) and GLx (`exit=0`, `0` console errors) spawn cleanly in-game with active spawn-shield `Cylinder` aura, HUD, and bot combat.

### 2. Vulkan RT Dynamic-Geometry CPU Pipeline Optimization (Round 2) and 32-Bit VA World BVH OOM Repair

- **Observed defects and CPU hot spots (on `8a4f44b9`, Win32 x86 compute RT):**
  1. **32-bit VA exhaustion on large compute world BVHs:** On `8a4f44b9`, MOHAA `m1l1` (549,248 world triangles, 319,993 `casting no q3map shadow` triangles) failed `RT_BvhAppend()` with `Vulkan RT: no memory for a BVH over 319993 triangles` and traced **0 frames**, because `RT_BvhGrow()` doubled capacities to powers of two (`1,048,576` tris = 48 MiB while holding the prior 12 MiB buffer; `1,048,576` nodes = 32 MiB while holding the prior 16 MiB buffer) while `s_rt.partition` (16.5 MiB) and BVH build scratch (`bounds`/`ids`, 9 MiB) remained resident concurrently.
  2. **Geometry cache thrashing and 5-pass cached-entity append:** `RT_GEOMETRY_CACHE_SLOTS = 16` caused 3,773 cache misses during Q3 `four` (`75.6%` hit rate), and each exact-pose cache hit performed five separate vertex/triangle passes (copy, transform, light-stamp, material remap, and motion topology hash).
  3. **PCIe write-combining (WC) BAR read-backs and redundant descriptor writes:** `RT_WriteFrameUniforms()` and `RT_UploadLights()` read back or incrementally mutated host-mapped WC uniform/storage buffers directly, and `RT_UpdateDescriptors()` rewrote ~40 Vulkan descriptor bindings every frame even when resources and attachments were unchanged.
- **Resolution:**
  - `code/renderervk/rt/rt_bvh.c` & `code/renderervk/rt/rt_backend.c`: Updated `RT_BvhGrow()` to free old buffers first when `used == 0`, cap over-allocation slack at 25% for `count >= 65536u`, and fall back to exact-size allocation on OOM; added `RT_BvhReserveExact()`; freed world-sized `s_rt.partition` before world BVH construction; and freed temporary `bounds`/`ids`/`nodes` sequentially before `RT_CreateStatic()` GPU uploads (~85 MiB peak 32-bit VA reduction).
  - `code/renderervk/rt/rt_geometry_cache.h` & `code/renderervk/rt/rt_backend.c`: Raised `RT_GEOMETRY_CACHE_SLOTS` from `16` to `64` under a strict `RT_GEOMETRY_CACHE_MAX_BYTES` (`16 MiB`) LRU budget with cached per-entry `topologyHash` and material-table validation; implemented single-pass zero-copy `RT_AppendCachedEntityFused()` using direct `const vkRtPackedVertex_t *` -> `vkRtPackedVertex_t *` pointers (avoiding 64-byte stack copies on 32-bit x86) that fuses copy, transform, light stamping, material remapping, and cached topology-hash reuse.
  - **x86 8-GPR empirical discipline:** Controlled MSVC x86 `/O2` microbenchmarking proved that fusing material remapping and 4-lane FNV-1a hashing into the uncached `RT_StampEntityVertices()` path spills x86 GPRs and regresses throughput (`+6.4%` to `+13.4%`). `RT_StampEntityVertices()` therefore remains spill-free alongside L1-hot `RT_RemapMaterials()` and `RT_MotionRecord()`.
  - `code/renderervk/rt/rt_backend.c`, `code/renderervk/rt/rt_vulkan.c`, & `code/renderervk/vk.c`: Buffered `RT_WriteFrameUniforms()` (`localU`) and `RT_UploadLights()` (`localLight`, plus animated-light timestamp/toggle cache) on the stack before contiguous `Com_Memcpy` to mapped GPU memory; dirty-tracked `RT_UpdateDescriptors()` via `s_rt.resourceGeneration`, `s_vkColorAttachmentChanges`, and cached `s_rt.sceneColorSampler` (~40 descriptor writes/frame reduced to 2/frame in steady state).
- **Automated evidence:** Extended `tests/rtx_geometry_cache_tests.py` (eviction past 64 slots and 16 MiB cap), `tests/rtx_bvh_refit_tests.py` (`RT_BvhGrow` 25% slack cap and `RT_BvhReserveExact`), and `tests/rtx_motion_identity_tests.py` (stack-buffered uniform/light upload, animated-light cache, dirty-tracked descriptors, zero-copy `RT_AppendCachedEntityFused`). All `tests/rtx_*_tests.py`, `rtcw_mesh_blink_tests.py`, `q3_ihv_model_animation_tests.py`, `mohaa_ray_geometry_tests.py`, and `static_spot_cone_tests.py` pass.

### 3. Repair of Eight Pre-Existing Broken Regression Tests on `main` (`8a4f44b9`)

Repaired eight regression tests whose source/stub harnesses had drifted behind earlier refactors on `main`:
1. `tests/q3_ihv_model_animation_tests.py` (`rtxRtCpuGeometry_t` -> `vkRtCpuGeometry_t`).
2. `tests/jka_cgame_host_tests.py` (included `snapshot_history.hpp`, updated `CL_FindSnapshot` signature match).
3. `tests/runtime_mdr_tests.py` (added `tess`, `vk`, `vk_flush_frame`, and `RB_EnsureFrame` stubs).
4. `tests/jka_demo_snapshot_tests.py` (included `../client/snapshot_history.hpp`).
5. `tests/rtx_raster_feature_parity_source_tests.py` (comment-skipping regex in `function_body()`, followed `vk_end_frame` -> `vk_finish_frame`).
6. `tests/rtx_lifecycle_tests.py` (`<stdlib.h>`, heap `image_chunks`, `staging_buffer.soft_cap`, teardown hooks).
7. `tests/rtx_global_fog_view_tests.py` (`vk_invalidate_main_layout()` stub and `descriptor_set.all_bound`/`mvp_stale` assertions after `vk.c` layout-invalidation refactor).
8. `tests/untrusted_asset_bounds_tests.py` (sliced `void CM_LoadMap(`..`void CM_ClearMap(` before matching `CMod_CheckLeafBrushes();` so it does not match `CM_LoadMapStreamed()` added in `8a4f44b9`).

## Architecture Invariant 11 Adoption Notes

- **FnQ3/FnQL systems adopted:**
  - `Kind::Flash` adapts retail's screen-space flash data (`origin`, `size`, `rgb`, `alpha`, line-of-sight visibility) into fnTech3's sprite path with widescreen-aware radius scaling `max(11.0f, 12.0f * tan(fovX * 0.5) * 1.05f)` so ultra-wide/16:9 displays do not clip screen flashes at retail's 4:3 minimum `11.0f` edge.
  - `Light` curves feed fnTech3's dynamic light system (GLx, Vulkan, and Vulkan RT path tracer) rather than a retail lightmap-only hack.
  - `OrientedParticle` (`RT_JKA_ORIENTED_QUAD`), `Line` (`RT_JKA_LINE`), and `Cylinder` curves draw through fnTech3's shared GLx/Vulkan/RT entity and polygon pipelines, preserving Fn lighting, bloom, fog, and post-processing.
- **Unserved / deferred items:** `localizedFlash`, `relative`, `Tail` `depthHack`, and chunk-model `Emitter` primitives remain explicit named refusals because they depend on unmeasured Ghoul2 bolt-attachment or chunk-model playback paths.
- **Retail-exact / fallback options preserved:** `r_rt_mode 0` raster fallback, `r_rt_backend 2` compute BVH path tracing, and `cl_menuAspect`/`r_aspectRatio` controls remain explicitly selectable.

## Performance & Verification Results

### 1. Clock-Invariant MSVC x86 `/O2` A/B Microbenchmark

Three interleaved rounds × 40 iterations over 60,000 vertices / 45,000 triangles / 200 entities (bit-exact output verified):

| Path | Baseline (ms) | Candidate (ms) | Delta |
| --- | ---: | ---: | ---: |
| Cached exact-pose entity append (5-pass -> 1-pass zero-copy fused + cached topology) | 1.085 | **0.749** | **-30.9%** |
| Uncached entity append (verified spill-free `RT_StampEntityVertices` + L1-hot remap/motion retained) | 1.000 (ref) | Kept spill-free | Avoided `+6.4%` to `+13.4%` x86 GPR spill regression |

### 2. Live Windowed Vulkan RT Compute Benchmarks (`meson/build/win32-dev/fntech3.exe`)

| Scene (Profile, Resolution) | Metric | Baseline (`8a4f44b9` / Round 1) | After Round 2 | Delta |
| --- | --- | ---: | ---: | ---: |
| Q3 `four` (`q3`, 960×540, 5 steady windows; matched GPU trace `14.84` vs `14.90 ms`) | `extract` steady median / mean | 0.310 / 0.340 ms | **0.250 / 0.236 ms** | **-19.4% / -30.6%** |
| Q3 `four` | `extract` steady min / max | 0.240 / 0.560 ms | **0.180 / 0.300 ms** | **-25.0% / -46.4%** |
| Q3 `four` | `rest` steady mean / max | 0.042 / 0.060 ms | **0.036 / 0.040 ms** | **-14.3% / -33.3%** |
| Q3 `four` | `cpu` steady median / mean / min | 1.090 / 1.354 / 0.880 ms | **1.040 / 1.114 / 0.690 ms** | **-4.6% / -17.7% / -21.6%** |
| Q3 `four` | Geometry cache misses / hit rate | 3,773 misses (`75.6%`) | **1,784 misses (`88.2%`)** | **-52.7% misses** |
| MOHAA `m1l1` (`mohaa`, 1280×720, 549,248 world tris, ~45k dynamic tris) | 32-bit VA world BVH build vs `8a4f44b9` | **OOM (`0` frames traced)** | **`334,340` nodes in `259.1 ms` (`0` OOM across 3/3 runs)** | **Restored** |
| MOHAA `m1l1` (23 steady windows vs Round 1 `live_rt_final`) | `rest` steady median / min | 0.080 / 0.070 ms | **0.030 / 0.020 ms** | **-62.5% / -71.4%** |
| MOHAA `m1l1` (vs Round 1 `live_rt_final`) | `extract` steady median / mean | 3.000 / 2.990 ms | **2.860 / 2.852 ms** | **-4.7% / -4.6%** |
| MOHAA `m1l1` (vs Round 1 `live_rt_final`) | `cpu` steady median (cumulative vs pre-R1 `6.890 ms`) | 5.270 ms (`6.890 ms`) | **4.990 ms** | **-5.3% (`-27.6%` cumulative)** |
| MOHAA `dm/mohdm1` (`mohaa`, 1280×720, 53,807 world tris, 7 steady windows) | World BVH / steady `cpu` median | — | `34,174` nodes in `47.6 ms` / **`0.070 ms`** (`extract 0.030`, `scene 0.010`, `rest 0.030`) | Verified (`exit=0`) |

### 3. Live Visual Captures (Engine `screenshotPNG`, Windowed, Isolated `.agents/temp/` Home Paths)

| Profile / Scene | Renderer | Resolution | Outcome & SHA-256 |
| --- | --- | --- | --- |
| `q3` `four` | Vulkan RT (compute) | 960×540 | `exit=0`; clean path-traced muzzle flash, specular stone/metal, dynamic brass/character; `626b5eeb601b58edcbd11707bd2fa7331cfc039644759058fb70112c6b025021` |
| `jka-mp` `mp/ffa1` | Vulkan (and GLx) | 1280×720 | `exit=0`, `0` console errors; live Vjun arena with translucent green spawn-shield `Cylinder` aura, HUD, Reborn bot; `fb461592814adb4032cf6a0244a9c9685ffe95bbe5b26e37028a69bcae8d6083` |
| `mohaa` `m1l1` | Vulkan RT (compute) | 1280×720 | `exit=0`; 549,248-tri night truck ride past briefing (`finishloadingscreen`), volumetric headlights, palm silhouettes, troops & HUD; `3cf4a5d7a8f60fe4ca1245774cc9bd9a652fe23d532b0091e97cea3b1c43e4ec` |

### 4. Automated Test Verification

- **Build:** `meson compile -C meson/build/win32-dev` — MSVC 19.44 x86 `/W4 /WX`, **0 warnings, 0 errors**.
- **Individual Meson suites (`1/302`..`301/302`):** **299 OK, 2 expected skips** (`fnql_audio_loopback`, `fnql_retail_factory_probe`), **0 failures** (the two tests that hit transient parallel load during `--num-processes 4`, `fntech3_jk2_ui_render` and `fntech3_audio_codec_profile`, both passed `2/2 OK` on immediate re-run).
- **All 643 `tests/*_tests.py` parallel audit:** Every Round 2 affected suite (`tests/rtx_*_tests.py`, `tests/jka_*_tests.py`, `tests/jk2_*_tests.py`, `tests/rtcw_mesh_blink_tests.py`, `tests/q3_ihv_model_animation_tests.py`, `tests/untrusted_asset_bounds_tests.py`, `tests/runtime_mdr_tests.py`, `tests/mohaa_ray_geometry_tests.py`, `tests/static_spot_cone_tests.py`, `tests/generate_docs_tests.py`, `tests/player_manual_tests.py`, `tests/changelog_tests.py`) passes with **0 failures** (`584/643` pass overall; the remaining 59 non-Meson/legacy tests fail or time out on unrelated pre-existing `main` drift such as `vk_invalidate_main_layout` in `renderer_draw_quad_tests.py` and `vulkan_bloom_state_tests.py`).

## Unrelated Issues Observed (Outside Scope)

1. **`jka-mp` `mp/duel6` & `mp/ffa3` `ACCESS_VIOLATION` in `CM_TraceThroughLeaf` (`cm_trace.c:737`) / `CM_TraceThroughBrush` (`cm_trace.c:610`):** Reproduces immediately after `CL_FirstSnapshot` before any EFX plays (`fx_debug 2` logs zero `Academy FX play` events; `mp/duel6` previously exited 0 on `4deb4cb6` before `ac0a415f`/`8a4f44b9`, whereas smaller `mp/ffa1` works).
2. **`jk2-mp` `ffa_bespin` open procedural entity boundary (`type=5`):** Live bot spawn in `jk2-mp` hits `ERROR: Jedi Outcast cgame procedural entity renderer boundary is open (type=5, flags=0x0)` (JK2 saber glow type 5 not yet routed through `RT_JKA_SABER_GLOW` in `jk2_render_adapter`).
3. **Pre-existing non-Meson `tests/*_tests.py` drift on `main`:** `tests/renderer_draw_quad_tests.py` and `tests/vulkan_bloom_state_tests.py` (among other non-Meson legacy scripts) fail on `vk_invalidate_main_layout` / `descriptor_set.all_bound` introduced prior to this round.
