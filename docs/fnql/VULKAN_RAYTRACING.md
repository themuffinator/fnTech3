# Vulkan Ray Tracing Contract

This document defines the unified Vulkan renderer's path-tracing subsystem
(`code/renderervk/rt/`), its compile-time and runtime gating, cvar contract,
safety boundaries, build options, and runtime validation gates. Current
fnTech3 changes and the comparison against Q2RTX are tracked in the
[RTX feature ledger](../fntech3/RTX_Q2RTX_PARITY.md) and the
[merge and overhaul record](../fntech3/2026-12-03-vulkan-rt-merge-and-overhaul.md).

## Status

fnTech3 ships **two renderer modules**: `glx` (`fnql_glx_<arch>`) and `vk`
(`fnql_vk_<arch>`). The former standalone `rtx` renderer module
(`code/rendererrtx/`, originally ported from
[FnQ3 commit `a78f78b`](https://github.com/themuffinator/FnQ3/commit/a78f78b7d8076311e96001ee47a2b064247b2c16))
has been merged into `code/renderervk/` under clean compile-time
(`-DUSE_VULKAN_RT` / Meson `-Dvulkan-rt=true`) and runtime (`r_rt_mode`)
gating. Fresh configurations default to `cl_renderer glx`; Vulkan defaults to
`r_rt_mode 0` (standard rasterization with zero ray-tracing overhead).

The unified Vulkan renderer has two operating states controlled by `r_rt_mode`:

- `r_rt_mode 0` (default): standard Vulkan rasterization. Neither ray-tracing
  device extensions (`VK_KHR_acceleration_structure`,
  `VK_KHR_ray_tracing_pipeline`, `VK_KHR_ray_query`,
  `VK_KHR_deferred_host_operations`), nor RT-only feature probes
  (`descriptorIndexing`, `bufferDeviceAddress`), nor RT intermediate images,
  BVHs, or light grids are requested or allocated.
- `r_rt_mode 1`: enables the path tracer (legacy value `2` is clamped to `1`),
  tracing through `VK_KHR_ray_tracing_pipeline` (+ inline `VK_KHR_ray_query`
  where supported) or, where the device lacks hardware ray tracing, a compute
  shader backend traversing the renderer's own SAH BVHs (`r_rt_backend` selects
  auto `0`, hardware `1`, or compute `2`). With `r_rt_require 0`, an
  unsupported device or failed primary trace falls back cleanly to complete
  Vulkan rasterization. With `r_rt_require 1`, capability or primary-dispatch
  failure is fatal; a raster-only frame is never reported as required-RT
  output.

For backward compatibility with older configs and scripts, `cl_renderer rtx`
and `renderer_switch rtx` remain accepted as deprecated aliases that log a
warning, load `vk`, and set `r_rt_mode 1`.

Release-quality native-RT claims still require reviewed runtime evidence on the
relevant operating-system, GPU, Vulkan loader, and driver matrix using
legitimate retail installations.

## Compatibility Boundary

The unified Vulkan renderer maintains the complete fnTech3 renderer contract:

- renderer API version 35, with the export table zero-initialized before
  optional entries are assigned; engine frame-event callbacks are optional and
  do not change any retail module ABI;
- Quake Live BSP version 47 alongside all other profile BSP formats, with every
  lump range validated before use;
- Quake Live advertisement cells, including loading-view refresh, cell display
  state, labels, and per-frame world submission;
- the host WebUI upload/draw export and runtime-sized RGBA shader registration;
- the retained FontStash host-text exports for drawing, measurement, metrics,
  and atlas diagnostics;
- `RDF_NOFIRSTPERSON` behavior for retail capture and view composition;
- `r_screenshotCaptureMode` metadata parity (`captureMode`, `captureColorSpace`)
  and six-face `screenshot ... cubemap` support (cubemap views automatically
  render via raster);
- the QL profile's own `r_fovCorrection` rule: retail Quake Live game modules
  keep a 4:3 vertical FOV and widen the horizontal one only for their four
  `r_aspectRatio` shapes (4:3, 5:4, 16:10, 16:9); on any other shape the
  renderer widens horizontal FOV relative to the preset without double-applying
  the 4:3 rule.

The renderer remains an engine module. It does not include, reconstruct, or
replace retail game modules (`cgame`, `ui`, `qagame`).

## Frame Ownership

Path tracing is deliberately restricted to an eligible primary view: a
center-eye, non-portal world view inside the screen and covering at least half
of it, traced into its own rectangle (Enemy Territory insets its main view by a
pixel). Portals, mirrors, stereo eyes, cube-map captures, smaller viewports,
HUD-only views, RTCW/ET portal skies, and other secondary work retain complete
raster behavior.

An eligible primary frame is composed in this order:

1. The raster base pass writes only depth for trace-owned surfaces. Opaque
   coverage uses a position-only pipeline; alpha-tested coverage retains its
   authored stage evaluation, including dependencies on earlier depth writes.
   Sky and portal surfaces keep their raster colour. Shadow maps are scheduled
   for actual raster receivers; those maps still include all needed casters.
2. The path tracer updates the frame's dynamic acceleration structures (or, on
   the compute backend, SAH BVHs), traces one primary ray per pixel against the
   world, posed entity models and first-person weapon, shades owned hits with
   their shader materials and the map's lights, denoises them with per-entity
   motion vectors and virtual reflection motion, and composites them over the
   raster colour.
3. The complementary raster overlay draws everything the tracer does not own:
   blended, additive and decal surfaces, deformed geometry, particles, beams,
   sprites, marks, flares, unsupported liquids and advertisements, plus the fog
   pass of each traced surface inside a fog volume. If tracing fails
   permissively, the renderer clears the partial base and draws the complete
   raster view with its required shadow maps, colour, lighting and fog instead.
4. World-space post effects, optional global fog, submerged view, motion blur,
   bloom, colour grading, tone mapping (with unified `linearToSrgb` /
   `encodeHdr10Linear` handling in `gamma.frag`), and the final output
   transform run in their defined order. Later HUD-only scenes remain
   raster-owned.

The base and overlay classifiers are complements (`RB_DrawSurfIncluded`,
`vk_rt_surface_owner`): every surface is drawn exactly once. Ownership comes
from the shader's stages alone (`rt/rt_material.c`): the tracer owns a surface
whose depth-writing base stage does not blend (with alpha-tested holes
classified strictly on the base stage rather than overlay stages); blended or
authored-special surfaces stay raster.

## Conservative Defaults

| Cvar | Default | Contract |
| --- | ---: | --- |
| `r_rt_mode` | `0` | `0` standard Vulkan rasterization (zero RT extensions or allocations); `1` path traces the main view. Latched: `vid_restart`. |
| `r_rt_require` | `0` | Permit honest raster fallback unless the operator explicitly asks to fail closed. |
| `r_rt_backend` | `0` | Trace with the hardware ray-tracing pipeline where offered, else with compute; forcing either (`1` or `2`) is explicit. |
| `r_rt_caps_report` | `1` | Compact capability summary at startup when `r_rt_mode 1`; `2` forces full capability probing and `vkinfo` detail. |
| `r_rt_material_maps` | `1` | Traced materials take a texture pack's material maps (rend2 words or companion images) when supplied; retail paks carry none. Latched. |
| `r_rt_parallax` | `1` | A material map's height field offsets the primary view's texture coordinates; `0` leaves the surface flat. |
| `r_rt_async_overlap` | `0` | Keep experimental queue overlap disabled. |
| `r_globalFog` | `0` | Do not load or apply optional map fog sidecars by default. |
| `r_fogMode` | `0` | Preserve the legacy BSP fog lookup unless analytic fog is selected explicitly. |
| `r_liquid` | `0` | Preserve authored liquid stages without the enhanced screen-space layer by default. |
| `r_underwater` | `0` | Keep the classic dry presentation while submerged unless requested. |
| `r_hdr` | `1` | Use high-precision scene storage that stays display-referred unless scene-linear mode is active. |
| `r_surfaceLightProxies` | `0` | Do not infer raster analytic emitters from compiled surface-light metadata by default. |

The dead `RTX_RT_MODE_RAY_QUERY (1)` stub was removed; inline `VK_KHR_ray_query`
is used automatically alongside `VK_KHR_ray_tracing_pipeline` for hardware
shadow/filter rays when `r_rt_mode 1` runs on the hardware backend.

## Capability and Safety Rules

Native activation is a negotiated device contract, not an extension-name guess.
The renderer verifies every required feature, entry point, limit, format,
descriptor layout, acceleration-structure property, shader-binding-table
alignment, and output transfer path before publishing an active RT mode. Core
Vulkan 1.2 feature promotion and extension aliases are both handled.

The renderer treats retail and mod content as untrusted input:

- BSP and advertisement lump offsets and sizes are validated before pointer
  arithmetic;
- geometry capacities use logical buffer sizes, not padded Vulkan allocation
  sizes, and byte/count arithmetic is checked before allocation or upload;
- indexed geometry is accepted or rejected as complete triangles so a bad index
  cannot reconnect unrelated vertices;
- IQM blend indices are validated against `num_joints` at load time, and
  partial-init Vulkan teardown guards null descriptor pools and command slots;
- optional fog and light sidecars enforce explicit byte, item, numeric, and
  nesting limits; non-finite values and trailing junk are rejected;
- WebUI dimensions are bounded before calculating RGBA upload bytes;
- material ownership remains strictly stage-driven;
- traced materials evaluate authored stages with bounded stage, modifier,
  material, and texture indices;
- map lights, light grid, alias table, and sun inputs are validated as finite
  and in range before GPU upload; entity lists grow dynamically with no fixed
  2,048-entity truncation;
- compute BVHs are bounded (at most 2^22 triangles, binned SAH splits to depth
  40 and middle splits beyond, leaves of up to 4 triangles or 64 when splitting
  stops paying) so the 64-entry GPU traversal stack cannot overflow;
- companion material maps are resolved through the shader image policy and
  never alias an image already drawn as a stage;
- trace/copy failures leave render-pass state recoverable for fallback (every
  error return after `vk_end_render_pass()` resumes
  `vk_begin_main_render_pass_load()`), or terminate a strict-RT run explicitly;
- dynamic acceleration structures count as built only for a frame recorded to
  the end; discarded frames clear history, camera, tone-mapper clear, and
  timestamps together.

Debug and diagnostic paths never weaken these checks.

## Building

Meson is the canonical build graph. Default modular builds build `glx` and `vk`
with Vulkan ray tracing compiled in (`-Dvulkan-rt=true`):

```text
meson setup meson/build-vk -Drenderers=glx,vk -Dvulkan-rt=true
meson compile -C meson/build-vk fnql_vk_x86
```

To omit the ray-tracing subsystem at compile time (zero RT code or shader
payloads in `fnql_vk_<arch>`, reducing Win32 DLL size by ~1.6 MiB):

```text
meson setup meson/build-vk-nort -Drenderers=glx,vk -Dvulkan-rt=false
meson compile -C meson/build-vk-nort fnql_vk_x86
```

CMake (`-DUSE_VULKAN_RT=ON|OFF`) and Makefile (`USE_VULKAN_RT=1|0`) expose the
same compile-time gate. A static renderer build is a separate linkage gate:

```text
meson setup meson/build-vk-static -Drenderer-dlopen=false -Drenderer-default=vk
meson compile -C meson/build-vk-static
```

On Windows, retail module compatibility still requires the Win32/x86 client. An
x64 diagnostic build (`-Dq3-only=true`) exercises 64-bit hardware ray-tracing
drivers and 64-bit Vulkan validation layers, but does not make x86 retail game
modules loadable in a 64-bit process.

Shader source and generated SPIR-V C payloads are one reviewed unit. After
changing any Vulkan or RT shader under `code/renderervk/shaders/`, run
`python code/renderervk/shaders/build_shaders.py`, validate the RT binaries
with `spirv-val --target-env vulkan1.2`, and run `--check` plus the shader and
source tests. Never hand-edit generated byte arrays.

## Runtime Smoke Probe

`scripts/rtx_runtime_smoke.py` launches a bounded windowed session against a
legitimate Quake Live Steam installation. The caller supplies the fnTech3
client and a retail map name; the script intentionally does not guess a map or
stage sample assets.

The probe:

- verifies Steam app ID `282440` and retail Quake Live install markers;
- passes the retail root through `fs_basepath` and `fs_steampath` without
  writing beneath it;
- creates a unique per-profile `fs_homepath` below `.tmp`;
- forces `r_fullscreen 0` and a bounded custom window;
- disables downloads, sound, optional presentation effects and async overlap to
  isolate renderer activation;
- never connects to a server and never synthesizes a Steam ticket or successful
  authorization decision;
- requests renderer diagnostics, captures a PNG screenshot, and collects all
  discovered console logs;
- validates the complete bounded PNG structure, chunk CRCs, zlib stream,
  scanline filters, requested dimensions, luminance range/variance, and black
  or white clipping before accepting the capture as runtime evidence;
- rejects fatal/Vulkan/validation diagnostics and writes a JSON manifest with
  executable and screenshot sizes/SHA-256 identities plus platform metadata.

Inspect a launch without creating files or starting the engine:

```text
python scripts/rtx_runtime_smoke.py \
  --exe <path-to-fntech3-client> \
  --retail-root <path-to-steam-quake-live> \
  --map <retail-map-name> \
  --profile all \
  --plan
```

Run the hardware-independent raster/fallback gate first (`cl_renderer vk`,
`r_rt_mode 0`):

```text
python scripts/rtx_runtime_smoke.py \
  --exe <path-to-fntech3-client> \
  --retail-root <path-to-steam-quake-live> \
  --map <retail-map-name> \
  --profile raster
```

Then run strict native RT (`cl_renderer vk`, `r_rt_mode 1`, `r_rt_require 1`)
on an RT-capable test machine:

```text
python scripts/rtx_runtime_smoke.py \
  --exe <path-to-fntech3-client> \
  --retail-root <path-to-steam-quake-live> \
  --map <retail-map-name> \
  --profile native
```

Unsupported hardware, a capability downgrade, a failed primary dispatch,
missing mode evidence, validation diagnostics, a missing, malformed, mis-sized,
uniform, or heavily clipped capture, timeout, or nonzero process exit all fail
`--profile native`. This strict result must not be replaced by a raster success
when reporting native-RT coverage.

Set `FNQL_RETAIL_QL_PATH` instead of passing `--retail-root` when useful. The
default artifact root is `.tmp/rtx-runtime-smoke`; each invocation adds a UTC
run ID and never deletes or reuses an earlier run.

## Validation Matrix

Keep these gates distinct:

1. Source-contract tests: API 35 exports, BSP 47/advertisements, zero-overhead
   `r_rt_mode 0` gating, `cl_renderer rtx` alias, hybrid ownership, absence of
   duplicate FOV correction, and the isolated smoke-command contract.
2. Shader tests: all 97 Vulkan/RT shader variants compile, generated payloads
   are fresh (`build_shaders.py --check`), all RT SPIR-V modules pass
   `spirv-val --target-env vulkan1.2`, descriptor bindings match host
   declarations, and all index/alpha paths are bounded.
3. Modular (`-Dvulkan-rt=true` and `-Dvulkan-rt=false`) and static builds with
   strict warnings on each maintained compiler.
4. Raster smoke (`r_rt_mode 0`) on non-RT and RT systems, verifying zero RT
   allocations and clean runtime toggle to `r_rt_mode 1`.
5. Strict native smoke (`r_rt_mode 1`, `r_rt_require 1`) on reviewed hardware
   and compute paths, including 64-bit `VK_LAYER_KHRONOS_validation` runs with
   zero validation errors.
6. Retail scene review covering BSP 47 advertisements, WebUI/host text, map
   transitions, portals, first-person suppression, entities, translucent and
   alpha-tested content, fog, liquids, resize, `vid_restart`, screenshots
   (including cubemaps), and clean shutdown.
7. Regression runs for GLx and Vulkan raster mode.

A plan-only manifest, a successful compile, or a raster-profile capture is not
native-RT runtime evidence.

## Path Tracer Reference

This section holds the technical detail behind the player-facing
[Ray Tracing Guide](../RAYTRACING.md): backend requirements, scope, lighting,
denoising, storage, and developer diagnostics.

### Tracing Backend Requirements

The path tracer has two tracing backends that render the same scene:

- **Ray-tracing pipeline** (hardware): a Vulkan 1.2 GPU and driver with
  `VK_KHR_acceleration_structure`, `VK_KHR_ray_tracing_pipeline`,
  `VK_KHR_ray_query`, `VK_KHR_deferred_host_operations`, buffer device address,
  and descriptor indexing, plus descriptor limits (2,048 sampled textures per
  RT stage) and shader-binding-table alignments. Primary and bounce rays use
  `VK_KHR_ray_tracing_pipeline`; hardware shadow and filter rays use inline
  `VK_KHR_ray_query` directly from `rt_main.rgen`.
- **Compute** (software): any Vulkan GPU with descriptor indexing,
  `VK_KHR_spirv_1_4`, and `VK_KHR_shader_float_controls`. It traverses SAH BVHs
  built on the host using FMA-safe slab bounds (`(box - orig) * invDir`).

Both require the renderer's storage-image and sampled-texture limits and output
image formats. `r_rt_backend 0` picks hardware when offered and compute
otherwise; the log prints which backend is active.

Driver capabilities can differ between x86 and x64. On the development
machine's NVIDIA driver, the 32-bit (x86) driver does not expose hardware RT
extensions, so the shared Win32 client traces via compute; the 64-bit
diagnostic build (`-Dq3-only=true`) traces with either hardware or compute.

`vkinfo` reports the selected device and capability state. Use
`r_rt_caps_report 1` for a compact summary when `r_rt_mode 1`, or
`r_rt_caps_report 2` for full capability probing and detail.

### Path Tracer Scope And Light Model

Each eligible main view is drawn in three steps: depth-only raster base for
trace-owned surfaces, path trace + denoise + composite, then complementary
raster overlay for everything not owned by the tracer.

The tracer owns:

- the world's opaque and alpha-tested surfaces, including curved patches;
- supported liquid surfaces, including small wave-deformed water, slime, and
  lava;
- models (MD3, MDR, IQM, RTCW/ET MDC/MDS/skeletal meshes, MOHAA TIKI models)
  and brush models such as doors and platforms;
- the first-person weapon. The player's third-person BODY casts shadows and
  appears in reflections while staying hidden from primary rays.

**Materials and PBR maps.** A traced surface evaluates its authored stages
(blend functions, `rgbGen`, `alphaGen`, `tcGen`, `tcMod`, `animMap` up to 64
frames, and base-stage alpha tests) using anisotropic samplers matching raster.
Optional OpenJK rend2-compatible companion maps (`_nh`/`_n`, `_specGloss`,
`_rmo`/`_orm`/`_rmos`/`_orms`/`_moxr`/`_mosr`, `_emissive`/`_luma`) and shader
keywords add normal mapping (with unit-length Z reconstruction before
`normalScale` amplification and horizon/view clamping), perceptual roughness,
metalness, occlusion (via Lagarde specular occlusion), and parallax relief.
Specular reflections use bounded GGX VNDF sampling (Dupuy & Benyoub 2023;
Tokuyoshi & Eto 2024) with smooth roughness fade (`0.40..0.75`, rough metals
retaining diffuse/hemisphere F0 energy) and Schlick/Cook-Torrance balance
heuristic MIS against surface lights.

**Lighting and light grid.** By default (`r_rt_lighting 0`), maps are lit from
their own placed light entities, surface lights (`q3map_surfacelight` and
emissive shaders, including time-varying `r_rt_animated_lights`), sky, and sun,
with no baked lightmaps. Each light-grid cell stores up to 64 static lights
selected by approximate irradiance importance and PVS visibility, with
`RT_GRID_CELL_OVERFLOW` flagging only cells that actually overflowed so
non-overflowing cells avoid wasting 25% of RIS candidates on global proposals.
Global fallback uses an O(1) Vose alias table (`rtAliasEntry_t`) combining
power weighting with a 10% uniform floor. Secondary bounces use
importance-weighted source selection (60% local emitters / 25% sun / 15% sky
when local lights are present) and shadow-terminator offsetting on curved
surfaces.

**Sky, camera, and tone mapping.** Procedural skyboxes sample exact cubemap
faces with deterministic tie-breaking on 45-degree diagonals. Linear camera
mode (`r_rt_camera 1`) runs a 256-bin log-luminance histogram with Eilertsen /
Mantiuk / Unger noise-aware histogram equalization blended with Reinhard behind
percentile auto-exposure (`r_rt_exposure_speed`, `r_rt_exposure_bias`,
`r_rt_tonemap_range`, `r_rt_tonemap_curve`), or fixed exposure with ACES filmic
tone mapping (`r_rt_exposure > 0`). Histogram equalization normalizes against
actually populated bins and smooths the CDF curve at the same rate as exposure.
Final display encoding for scene-linear output lives in `gamma.frag`
(`linearToSrgb` / `encodeHdr10Linear`).

**Denoising, motion, and memory layout.** Direct, indirect, and specular
channels maintain independent temporal histories with time-based response
constants (35 ms reactive direct response vs slower indirect integration),
virtual reflection motion vectors for specular reprojection during camera
rotation/translation, and dual-scale variance-guided à-trous filtering (3
passes for specular, 4 for direct/indirect, using shared-memory halo caching
and reciprocal-depth plane stops). Still-view accumulation preserves unbiased
stochastic FP16 rounding up to 2,048 samples and hashes dynamic vertices only
when both camera and game clock stand still.

Intermediate RT storage uses **21 images packed into 1 device-local memory
pool** (~152 bytes/pixel: `R32_UINT` RGB9E5 reflectance, `RG16_SFLOAT` mean/std
moments, `RG32_UINT` packed geometry/motion, and half-float radiance/history
targets) -- **86.72 MiB at 960 x 540** (~139 MiB at 1280 x 720, down 22.9% from
the earlier 25-image 112.50 MiB / 180 MiB layout). Packed geometry vertices are
64 bytes (20% smaller than the prior 80-byte layout with unused tangents
removed).

**Frame pacing.** `r_rt_low_latency 1` waits for at most one GPU frame in
flight before OS input polling and acquires presentation there too. `2` allows
two GPU frames; `0` restores late waits.

### Developer Diagnostics

- `r_rt_debug_visualizer`: `1` reflectance, `2` shading normal, `3` denoised
  light, `4` raw light, `5` specular, `6` emission, `7` temporal history, `8`
  view depth, `9` motion, `10` clay lighting view, `11`/`12` direct/indirect
  illumination, `13` temporal reactivity.
- `r_rt_perf_timing 1` (interval `r_rt_perf_interval`) prints GPU pass timings,
  rolling 256-sample CPU p50/p95/p99, active backend, indirect divisor, image
  pool VRAM, geometry cache/refit counters, upload heap placement, and CPU
  extraction/upload/BVH breakdown. `2` prints per-frame monotonic CPU events.
- `r_rt_device_local 0` (latched) forces portable host-visible buffers for heap
  comparisons.
- `r_rt_test_caster "x y z halfWidth [noShadow]"` submits a scripted 56-unit
  BODY box for shadow tests; `r_rt_test_fail_trace 1` exercises full raster
  recovery or strict-RT failure.
- `r_rt_pick [x y z dx dy dz]` inspects the traced surface under the crosshair
  or ray; `r_rt_lightinfo [x y z]` lists sampled lights at a point.
- `r_rt_debug_light <n>` isolates light `n` (`-1` restores all lights), and
  `r_rt_debug_light_mode` shows lit (`0`), unshadowed (`1`), shadow blocker
  class (`2`), or filter transmittance (`3`).
- Vulkan-wide debug controls: `r_vk_debug_validation 1` (latched, enables
  `VK_LAYER_KHRONOS_validation`), `r_vk_debug_markers`, `r_vk_debug_framegraph`,
  and `r_vk_debug_lifetime`. Keep these off during normal play.

## Known Limits

- Six-face `screenshot ... cubemap` captures are supported by the unified
  Vulkan renderer and render their six cube faces through the raster path
  (because `vk_rt_primary_view_eligible()` excludes cube-capture views);
  ordinary screenshots, clipboard BMP capture, AVI frames, and levelshots
  capture the active traced or raster frame.
- Entity models are traced when their format is posed by the tracer (MD3, MDR,
  IQM, MDC, MDS, ET skeletal meshes, MOHAA TIKI, and brush models). Other
  entity types and formats (sprites, beams, rails, IHV beams, Alice/F.A.K.K.2
  TIKI models) keep raster ownership and are neither shadowed nor reflected.
- Portals, mirrors, stereo/cube views, viewports under half the screen, and
  later secondary scenes remain raster-owned.
- Raster-overlay pixels are composited after path tracing and are not
  retroactively relit by the RT pass.
- Participating media are not traced: fog volumes and global fog remain raster
  passes over the traced colour.
- A complete maintained GPU/driver promotion corpus across all sixteen profiles
  has not been established; keep `r_rt_mode 0` as the safe default until that
  matrix is closed.
