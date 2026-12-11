# Alice compatibility round (2026-12-11)

## Scope

This round audited the remaining American McGee's Alice (`alice`) compatibility
gaps across the client, renderers (GLx, Vulkan raster and Vulkan path tracing),
UI, savegames, damaged-input hardening, audio backends and full campaign
progression, verified every behaviour against retail `alice.exe` (SHA-256
`8aa22917...`), `base/fgamex86.dll` and `base/cgamex86.dll` from the pinned
legitimate retail installation, and added live campaign, visual, audio and
fault-probe evidence. The machine-readable companion is
[2026-12-11-alice-compatibility-round.json](2026-12-11-alice-compatibility-round.json).

Retail `alice.exe` is SafeDisc-wrapped and cannot execute on this host. No
retail peer, retail-written save, retail-recorded demo or live retail frame
comparison has run. Every Alice gate in
[`COMPATIBILITY.md`](COMPATIBILITY.md#alice-gate-matrix) therefore remains
partial, and the release gate remains closed.

## Build and conditions

- **Base commit:** `a4e73fb02a2c2476996c8373e9034fbb60ffcdd0` plus this round's
  changes, built in place in `meson/build/win32-dev` (Windows x86, MSVC
  Visual Studio 2022 `amd64_x86`).
- **Built binaries:**
  - `fntech3.exe`: SHA-256 `ea39122144f60a454bf90d1af764e01947322bb051563c2d76846b3f6902f7bd`
  - `fnql_glx_x86.dll`: SHA-256 `f2c55c5b8cc362014868817a2338f2721d55acaf851e8f65193111b44939502c`
  - `fnql_vk_x86.dll`: SHA-256 `d46fb641fa0e32b52c60b8067c0a47e8f7eff8ea3b841e5d661382544f8a3fab`
- **Installation:** legitimate retail Alice installation (`E:\Games\Alice`,
  read-only; every probe recorded `installationUnchanged: true`).
- **Runtime conditions:** windowed (`+set r_fullscreen 0`), private desktops
  (`WindowsPrivateProcess`), isolated homes under `.tmp/alice-gap-run/`, no OS
  mouse or keyboard injection, engine `screenshotPNG` captures only.

## Changes and observed retail contracts

### 1. Polygon `renderfx` view filtering and sky-portal fog skip

**Observed.** Retail `alice.exe` (`0x0049149b`, `0x004914de`,
`0x00491387..0x004913c2`) carries `renderfx` on every scene polygon, skips the
fog volume lookup for sky-portal polygons (`RF_SKYENTITY`), and filters
polygons by `RF_THIRD_PERSON`, `RF_SKYENTITY`, `RF_PORTALENTITY` and
`RF_DUALENTITY` against the current view (`isPortal` / `isSkyPortal`).

**Changed.** Bumped `REF_API_VERSION` from 35 to 36, added
`AddAlicePolyToScene` to `refexport_t` (`code/renderercommon/tr_public.h`),
stored `aliceRenderfx` on `srfPoly_t` and implemented `RE_AddAlicePolyToScene`
and `R_AlicePolyInView` identically in both `code/renderer/` and
`code/renderervk/`, and forwarded `renderfx` from `CL_AliceAddPolyToScene`
(`code/client/client_alice_cgame.hpp`). Verified by the compiled production
C11 probe `tests/alice_poly_view_and_rt_tests.py` and
`tests/alice_renderer_parity_tests.py`.

### 2. Missing TIKI animation files

**Observed.** Retail `alice.exe` (`0x004a1fbf`, `0x004a63f1`, `0x004a6499`)
aborts drawing a skeletal or vertex TIKI entity when its selected animation has
no loaded frames (`frames < 0`) and prints `"R_AddSkelSurfaces: couldn't get
anim %d in '%s'\n"` or `"R_AddTikiSurfaces: couldn't get anim %d in '%s'\n"` at
developer verbosity.

**Changed.** `RA_TikiCheckAnimation` (`code/renderercommon/tr_alice_tiki.cpp`)
now returns `qboolean`, emits retail's developer diagnostic when `frames < 0`,
and causes `R_AddAliceTikiSurfaces` in both renderers to skip drawing the
missing animation rather than drawing a stale or unposed mesh. Verified by
`fntech3_alice_tiki_render` (`tests/alice_tiki_render_tests.cpp`).

### 3. True additive screen fade

**Observed.** Retail `alice.exe` (`DrawAddBox`, `0x00499250`) draws additive
screen fades (`cam_fadeout(..., 1)` / `STAT_ADDFADE == 1`, used in
`maps/pandemonium.scr`) with `GL_State 0x422` (depth test disabled, `GL_ONE` /
`GL_ONE`), adding the fade RGB directly onto the scene. fnTech3 had
approximated additive fades with alpha blending.

**Changed.** Added internal `<aliceAdditiveWhite>` shader (`GLS_DEPTHTEST_DISABLE
| GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE`) in both GLx and Vulkan
(`tr_shader.c`), wired `CL_AliceWhiteAdditive()` / `CL_AliceFillAdditive()` in
`code/client/cl_alice_font.cpp` and used it for `screen::Fade::Additive` in
`code/client/cl_alice_screen.cpp`.

**Measured.** Running `script cam_fadeout 2.0 0.45 0.45 0.45 1 1` live on
`garden1` (`timescale 0` pre/mid snapshots):

- GLx (`addfade-glx`): center mean rose from `23.31` to `111.37`, median channel
  delta `+88`, `0` channels darkened (an alpha blend with `0.45` grey would
  clamp near `115` and darken highlights above it).
- Vulkan (`addfade-vk`): center mean rose from `23.71` to `114.76`, median
  channel delta `+91`.

### 4. Controls Audio Options `s_loadas8bit` and `updatemenus` server command

**Observed.** All 21 cvars linked in `ui/controls.urc` were audited; only
`s_loadas8bit` (`"Force 8bits"`, registered in `alice.exe` `0x0044c765` with
default `"1"`, `CVAR_ARCHIVE | CVAR_LATCH`) was unregistered. Retail also serves
the `"updatemenus"` server command (`0x004c36f0` -> `0x004c5070`), calling
`UpdateUIElement` and `UpdateData` across every widget on every loaded menu.

**Changed.** Registered `s_loadas8bit` (`"1"`, `CVAR_ARCHIVE_ND | CVAR_LATCH`)
under `Com_GameIsRitual()` in `code/client/cl_main.cpp` (noting that fnTech3's
audio backends retain full sample precision per Invariant 11 rather than
downsampling to 8-bit). Implemented `CL_AliceUIUpdateMenus()` in
`code/client/cl_alice_ui.cpp` and dispatched it on `"updatemenus"` in
`CL_AliceGetServerCommand`.

**Measured.** `controls-audio` and `controls-audio-clean` confirmed
`"s_loadas8bit" is:"1" default:"1"` and rendered the Controls Audio Options
panel with the `Force 8bits` checkbox checked.

### 5. Vulkan RT parity, Alice lighting law, and Ritual `RF_NOSHADOW`

**Observed.**
1. **Lighting law:** `alice.exe` (`0x005004a0`) uses point-light constant
   `30,000` with `r_mapOverBrightBits 0`, whereas Quake III and F.A.K.K.2 use
   `7,500` with `r_mapOverBrightBits 2` (4x shift). Empirical fits against baked
   lightmaps in `funhouse.bsp`, `garden1.bsp`, `utemple.bsp` and `potears2.bsp`
   confirmed `30,000` for inverse-square and linear (`spawnflags 1`) lights. A
   census of all `8,908` lights across all 36 Alice BSPs against lump 17
   (`mapspherel_t`) confirmed `spawnflags 2` (`90` lights omitted from lump 17)
   maps to `RT_LIGHT_NO_MODELS`, and `angles`-directed spotlights (`2` lights in
   `wchess1.bsp`) use `(radius + 16) / 64` (`1.25`).
2. **Frustum-culled and motion-tracked TIKI models:** `RT_EntityClass` traced
   every `MOD_ALICE_TIKI` indiscriminately, `vk_rt_append_alice_entity_geometry`
   assumed `R_AddAliceTikiSurfaces` had already posed every entity (so
   frustum-culled skeletal models vanished from shadows and reflections), and
   `RT_MotionRecord` lacked `entityNumber` for Ritual entities.
3. **Light-fixture `noshadow` occlusion (`funhouse` discovery):** Visual
   inspection of `funhouse` under Vulkan RT (`r_rt_debug_light 18` / `14`,
   `r_rt_debug_light_mode 2`) revealed that `models/obj_chandelier.tik` blocked
   shadow rays from all six chandelier lights placed inside its candle cups,
   plunging the central pit (`textures/funhouse/hatter_painting`) and room into
   darkness (`pit_mean = 2.73` vs raster `59.83`). Disassembly of retail
   `fgamex86.dll` proved `Entity::Entity` (`0x10138b36`) sets
   `FNTECH3_ALICE_RF_SHADOW` (`0x800`) on every entity by default,
   `Entity::NoShadow` (`0x1013f670`) clears `0x800` for `.tik` files with
   `noshadow` (`343` of `800` Alice `.tik` files, including `obj_chandelier.tik`
   and `candle.tik`), and `cgamex86.dll` (`0x300260ad`) preserves `0x800`
   regardless of `cg_shadows`. `CL_AliceRenderFx` never mapped unset `RF_SHADOW`
   to `RF_NOSHADOW`.

**Changed.**
- `code/renderervk/rt/rt_lights.c`: added `RT_LIGHT_ALICE_POINT_SCALE 30000.0f`,
  Alice `spawnflags & 2` -> `RT_LIGHT_NO_MODELS`, Alice `angles` spotlights, and
  `"Alice"` lighting model reporting.
- `code/renderervk/tr_alice.c`, `code/renderervk/rt/rt_backend.c`,
  `code/renderervk/rt/rt_vulkan.c`, `code/renderercommon/tr_types.h`: added
  `R_AliceTraceable` (keeping sky, portal-only, `customShaderPass` and
  crossfading TIKI entities on raster), `R_AliceTracePose` (posing
  frustum-culled skeletal/vertex TIKI entities on demand without mutating
  `ent`), and Ritual `entityNumber` motion tracking.
- `code/client/client_alice_cgame.hpp`: mapped `!( aliceFx & FNTECH3_ALICE_RF_SHADOW )`
  to `RF_NOSHADOW` in `CL_AliceRenderFx` (also fixing dynamic-light shadow-map
  occlusion through light fixtures in GLx and Vulkan raster while keeping
  Alice, characters and doors casting shadows).

**Measured (Vulkan RT vs Vulkan raster, 800x600 `screenshotPNG`, 0 Vulkan validation errors):**
- `garden1` (`r_rt_lighting 2`): mean brightness rose from `21.77` (`0.822x`
  raster `26.49`, Alice region `11.81` vs raster `18.18`) before this round to
  `31.01` (`1.170x` raster with traced bounce, Alice region `17.45` — 96% match
  to raster, left grass arches clearly visible).
- `funhouse` (`r_rt_lighting 0` / `2`): before the `RF_NOSHADOW` fix, whole
  frame mean was `9.23` and central pit mean was `2.73` (raster `22.02` /
  `59.83`); after the fix, whole frame mean rose to `27.46` (`r_rt_lighting 0`)
  and `28.14` (`r_rt_lighting 2`), central pit mean rose to `73.61` / `73.05`,
  and actors still cast crisp ray-traced shadows.
- `wchess1` (`r_rt_lighting 2` vs raster): sun shadows, courtyard bounce,
  `angles` spotlights and checkerboard sky rendered cleanly alongside raster.

### 6. Pre-existing investigation items settled

- **`gamemap *<map>`:** Disassembly of `alice.exe` `SV_GameMap_f` (`0x00450d2d`)
  and `SV_Map` (`0x00454ff0`) confirmed retail passes `*` untouched without
  stripping it, and no shipped Alice map uses `*`. No change required.
- **`add` / `subtract` / `scale` console commands:** Full pak scan confirmed
  zero Alice `.cfg`, `.urc` or `.scr` files invoke these as console commands.
- **Fresh-process `loadgame` `Can't find animation 1`:** Confirmed in
  `fgamex86.dll` `G_ArchiveEdict` (`0x100ad47b`) and `cgamex86.dll`
  (`0x30025016`): retail archives `s.modelindex` as a raw integer, so reloading
  on the running level reuses configstrings with zero warnings, while a fresh
  process clears configstrings as `alice.exe` (`0x00455171..0x004551bb`) does.
- **Pre-existing broken tests repaired:** `tests/alice_audio_backend_tests.py`
  (missing `S_MutedByWindowState()` stub) and `tests/alice_snapshot_source_tests.py`
  (missing 5th `cl` argument in `SV_AddEntitiesVisibleFromPoint`).

## Presentation features adopted (Invariant 11)

Alice runs on fnTech3's shared presentation subsystems rather than a copy of
the retail renderer or Miles audio stack:
- **Vulkan path tracing (`r_rt_mode 1`):** adopts the full compute/hardware RT
  lighting, bounce, shadow and temporal pipeline fed by Alice's 30,000-scale
  point/linear/spotlight entities, `spawnflags 2`, `alphashadow`, TIKI pose
  extraction and `RF_NOSHADOW` mapping.
- **Raster lighting & sidecars:** GLx and Vulkan raster use dynamic-light
  shadow maps, per-level sun shadows, and the shipped 36-map static light and
  audio zone sidecars.
- **Audio:** OpenAL (with EFX reverb sends, distance attenuation, occlusion and
  audio zones; HRTF unavailable on this host's generic `OpenAL32.dll` wrapper,
  reported honestly by `s_info`) and legacy SDL3/DirectSound mixer both run
  Alice's sound and `.mus` soundtrack systems cleanly; `s_loadas8bit` is kept
  as a compatibility cvar while preserving full sample precision.

## Automated tests and live verification

### Native and Python automated suites

- Native Meson Alice & F.A.K.K.2 tests (`meson test -C meson/build/win32-dev
  --print-errorlogs *alice* *fakk*`): **25/25 OK**.
- Python automated suite across 46 Alice, Ritual, F.A.K.K.2, RT, ABI and
  documentation test files: **285 passed, 0 failed, 3 skipped** (skipped only
  where retail `fakk2.exe` 1.02 was not present in the environment).

### Damaged-input fault probes

- **Demos** (`scripts/probe_demo_faults.py --profile alice --fuzz 16 --seed 20261211`,
  from a 34,100-byte `garden1` recording): **23/23 passed** (`3` completed, `20`
  rejected, `0` stalled, `0` crashed, `0` hung); all 7 fixed variants matched
  their expected outcomes.
- **Savegames** (`scripts/probe_alice_save_faults.py --map garden1 --fuzz 12
  --seed 20261211`, base save written after a `gamemap` transition so `.ssv`,
  `.sav` and `.spv` all exist): **32/32 passed** (`28` rejected, `4` loaded,
  `0` crashed, `0` faulted, `0` hung).
- **FAKK 42 BSPs** (`scripts/probe_bsp_faults.py --profile alice --map garden1
  --fuzz 16 --seed 20261211`, extended for 20-lump FAKK 42 / 12 maps, run in
  4 batches covering all 100 variants: all 20 lumps × offset/length faults,
  header ident/version, truncations, node tree cycle/self/shared-path, and 16
  seeded lump-body fuzzes): **100/100 handled safely** (`12` loaded, `88`
  rejected, `0` faulted, `0` crashed, `0` hung). Two runs hit a transient
  Windows NVIDIA OpenGL kernel driver teardown delay after `TerminateProcess`
  following clean rejection (`lump8-length-huge`, `lump14-offset-past-end`);
  both re-ran cleanly in the subsequent batch.

### Audio backends (live)

- **OpenAL** (`s_backend=openal`, `--sound`, `garden1` -> `gamemap gvillage`):
  `exitCode 0`, EFX enabled (`eaxreverb`, 1 aux send, `inverse_clamped`),
  `sound/music/garden1.mus` -> `snd_restart` -> `sound/music/gvillage.mus`,
  `0` errors, `installationUnchanged: true`.
- **Legacy** (`s_backend=legacy`, `--sound`, `garden1` -> `gamemap gvillage`):
  `exitCode 0`, SDL3 DirectSound (`2 channels`, `16 samplebits`, `22050 Hz`),
  `sound/music/garden1.mus` -> `snd_restart` -> `sound/music/gvillage.mus`,
  `0` errors, `installationUnchanged: true`.

### Full 36-map campaign walk and fresh-process save reload sweep

Walked all **39 campaign transitions** in retail `ui/maplist.scr` order
(all 36 unique Alice maps plus all 3 hub returns: `fortress1$fortress1_start2`,
`skool1$skool1_start2`, `wforest$wforest_start2`) in a single live `fntech3.exe`
session via `map gvillage` followed by 38 `gamemap <next$spawn>` transitions
carrying persistent `config_current.spv` and writing a save (`savegame`) on
every step:
- **Phase 1 (live walk):** `39/39` maps reached `CL_FirstSnapshot` and wrote
  complete `.ssv`, `.sav` (638 KB–1.78 MB), `.spv` (steps 2–39, 92–124 B) and
  `.tga` (256x256 saveshot) files, `CAMPAIGN_WALK_COMPLETE`, `exitCode 0`,
  `0` errors.
- **Phase 2 (fresh-process `loadgame`):** all **39/39** saves reloaded cleanly
  in fresh `fntech3.exe` processes (`CL_FirstSnapshot`, `RELOAD_OK`, `exitCode 0`,
  `0` errors), `installationUnchanged: true`.
