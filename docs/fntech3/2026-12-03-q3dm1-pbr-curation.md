# Curated 4x PBR Material Pack for q3dm1, 2026-12-03

The earlier 1x procedural `q3dm1` material set (`.tmp/rtx-pbr-q3dm1`, 72 world
textures) was removed and replaced with a curated 4x neural-upscaled,
physically calibrated PBR pack covering all 96 lit, multi-stage overlay,
mapobject, pickup, and weapon textures used by retail `q3dm1`. Its methodology
and visual expectations draw on `openQ4-Remaster` (reference observation only),
adapted to fnTech3's unified Vulkan path tracer (`r_rt_mode 1`) and raster
renderer (`r_rt_mode 0`). Built and verified on commit
`7429bff8bab3f42dfafd742a56a34fb60ea64f52`. The
[JSON companion](2026-12-03-q3dm1-pbr-curation.json) records the binary
identities, commands, per-view figures, and material summary.

Nothing in this round modifies engine binaries, module ABIs, wire/demo/save
contracts, or compatibility gates. Because all derived textures and
`zz-q3dm1-pbr.pk3` originate from the user's retail `pak0`-`pak8` archives,
they remain strictly untracked under `.tmp/q3dm1-pbr/` (invariant 8), and the
retail installation stays read-only.

## Scope and asset audit

Auditing `maps/q3dm1.bsp` (lumps 0, 1, 13), retail shader scripts in
`pak0`-`pak8`, and every spawned pickup/weapon MD3 yielded **96 textures**:

- **81 world and mapobject images**, recovering **9 multi-stage hero surfaces**
  omitted by the earlier 72-texture set (`center2trn`, `skullarch_b`,
  `demon_block15fx`, `largerblock3b_ow`, `killblockgeomtrn`,
  `largerblock3blood`, `chapthroatooz`, `computer_blocks17`,
  `pentagram_light1_blend`), plus `lion_m`.
- **15 pickup and weapon images** (`newred`, `shard2`, `machammo`/`2`,
  `plasammo`/`2`, `shotammo`/`2`, `shotgun`, `plasma`, `rocketl`/`2`,
  `machinegun`, `gauntlet1`/`2`).
- Contact-sheet inspection identified 9 opaque retail TGAs carrying stray
  all-zero alpha (`skull_door_a`-`f`, `skullarch_a`/`c`,
  `km_arena1tower_short`, forced opaque RGB) and 6 environment-map alpha masks
  (`newred`, `shard2`, `machammo`, `plasammo`, `shotammo`, `gauntlet2`), whose
  alpha informs specular/metal response while preserving raster blend behavior.
- `scripts/00_q3dm1_pbr.shader` overrides stock shader definitions cleanly via
  alphabetical load order in `ScanAndLoadShaderFiles`, preserving every retail
  stage, `$lightmap`, `surfaceparm`, `q3map_surfacelight`, `animMap`, and blend
  contract while attaching `normalHeightMap`/`normalMap`, `parallaxDepth`,
  `ormsMap`, and `emissiveMap` words.

## Pipeline design (`.tmp/q3dm1-pbr/build_q3dm1_pbr.py`)

1. **4x neural super-resolution benchmark and per-archetype blends.**
   Five upscalers (`4xLSDIRplusC`, `4x_NMKD-Siax_200k`, `4xNomos8kSC`,
   `RealESRNet_x4plus.pth`, `4x-UltraSharp.pth`) were benchmarked on 7 hero
   `q3dm1` textures before selecting per-archetype blends:
   - `stone`: 55% `4xLSDIRplusC` + 45% `4x_NMKD-Siax_200k`
   - `metal`: 75% `4x_NMKD-Siax_200k` + 25% `4xNomos8kSC`
   - `grate`: 60% `4xNomos8kSC` + 40% `4x_NMKD-Siax_200k`
   - `flesh`: 75% `4xLSDIRplusC` + 25% `4xNomos8kSC`
   - `clean` (alpha masks & pure glow stages): 100% `RealESRNet_x4plus.pth`
   Each texture uses exact per-axis wrap vs. reflect padding (24 source
   texels), halo-free distance-transform RGB dilation across alpha holes,
   4-iteration low-frequency back-projection onto the original retail source,
   per-axis seam healing, and luminance-preserving chroma-speckle suppression.
2. **Archetype-specialized height, parallax, normals, and AO.**
   Sixteen hand-tuned archetypes (`masonry`, `flagstone`, `slate`,
   `skull_wall`, `stone_plaster`, `mud_cracked`, `stone_bronze_inlay`,
   `ornate_bronze`, `statue_bronze`, `metal_plate`, `metal_grate`,
   `rusted_iron`, `wood`, `flesh_wet`, `cloth_banner`, `weapon_item`) plus
   spatial region masks for mixed stone/metal/glass/blood/coil/torch-shaft
   hero surfaces. Broad stone, slate, mud, skull, and organic surfaces carry
   `_nh` parallax height (`0.016`-`0.030`); flat riveted plates, grates,
   rust, carvings, and UV-atlas models emit normals alone (`_n`).
3. **Physical rust, oxidation, and verdigris separation on metals.**
   Every metallic and mixed-metal material (66 total) uses a substrate-aware
   corrosion classifier (`rust_mode`: `iron_heavy`, `iron`, `bronze`, `weapon`)
   combining exact HSV hue, saturation, red-over-blue/red-over-green iron-oxide
   slope, local grain variance, and cavity AO:
   - **Iron/steel substrates** (`iron_heavy` for `pitted_rust*`, `iron01_e`,
     `blocks17floor2`, `xian_tourneyarch_inside2`, `xstairtop4bbrn`,
     `xstepborder3brn`; `iron` for `metalsupport4b`, `metalsupsolid`,
     `km_arena1tower4*`, `iron01_ntech3`, `supportborder_blue_*`,
     `metalbridge06*`, `baseboard04`, `baseboard09_*`, `gratetorch2b`,
     `woodceiling1b_dark`): separates cool/neutral bare steel and bright rivets
     from ferric-oxide rust blooms and olive corrosion.
   - **Antique bronze substrates** (`bronze` for statues, gothic arches,
     columns, medallions, with a dedicated `torch_iron_shaft` region on
     `storch_tall` separating its rusted iron sconce shaft from the bronze
     skull): keeps smooth golden-amber convex bronze conductive while masking
     deep crimson rust, oxidized crevices, and greenish verdigris patina.
   - **Weapon/item substrates** (`weapon`): separates brushed gunmetal from
     matte dark rust grime, glossy painted enamel, and wet crimson blood.
   - **Multi-channel physical coupling:** rust and verdigris drive metallic to
     strict zero via `(1 - corrosion)^2`, push roughness to porous matte
     `0.88`-`0.97`, lower dielectric `F0` (`spec = 0.36`, `F0 ≈ 0.029`), add
     micro-cavity AO (`-10%`), withhold conductor albedo lift, and whiteout-blend
     fine porous corrosion micro-pitting normals over rusted areas while keeping
     adjacent bare steel plates and rivets architecturally smooth.

## Live visual lookdev iterations (observed)

Four full build-and-capture rounds were visually audited side-by-side against
stock retail at 1280x720 across 6 fixed `q3dm1` views (`v1_courtyard`,
`v2_center_arena`, `v3_arch_statue`, `v4_corridor_skulls`, `v5_hellmouth`,
`v6_medallion_close`) using `scripts/rtx_probe.py` on Win64 HW RT
(`ray_tracing_pipeline`, `r_vk_debug_validation 1`):

- **Iteration 1 -> 2:** Eliminated broad wavy normal distortion on riveted
  iron plates (`plate_height` tight bandpass + dead-zone) and pitted rust
  (`pitted_height`), and moderated over-metallic painted iron/bronze/gunmetal.
- **Iteration 2 -> 3:** 1:1 crop inspection exposed two engine-specific lookdev
  interactions:
  1. Clamping linear dielectric albedo at `0.015` (`33/255` sRGB) and applying
     strong conductor F0 lift washed out dark gothic recesses (`km_arena1archfinald_mid`,
     `baseboard09_*`, `metalsupport4b`). Lowering the linear floor to `0.0015`
     (`~5/255` sRGB) and restraining F0 shadow rescue restored retail contrast.
  2. In `rt_denoise_atrous.comp`, specular radiance (`u_filterSpecular`) is not
     demodulated by albedo/F0 and is filtered across 5 wavelet passes when
     `roughness >= 0.35`. Mid-roughness metallic surfaces (`R = 0.38`-`0.56`,
     `M = 0.40`-`0.56`) fired noisy broad reflection rays (`reflFade > 0`) that
     blurred into milky haze over `metalbridge06`, `baseboard09_e`, and
     `metaldemonkillblock`. Calibrating roughness and metallic caps restored
     razor-sharp 4x floor/wall texture fidelity and cut 6-view capture time from
     49.3 s to 24.5 s.
- **Iteration 3 -> 4 (physical rust pass):** Visual contact-sheet audit of all
  metal/mixed-metal textures caught under-detected iron oxide on `pitted_rust`
  (23% -> 96%), `metalsupport4b` (0.6% -> 41%), `metalsupsolid` (13% -> 52%),
  `km_arena1tower4` (8% -> 55%), `iron01_e` (8% -> 98%), `supportborder_blue_b`
  (4% -> 26%), and `baseboard09_e` (43% -> 73%). Moving rusted areas to matte
  dielectric iron oxide with porous micro-pitting also removed the residual
  torch specular glare spot on the rusted `baseboard09_e` trim in
  `v2_center_arena` and produced clean steel-rivet vs. matte-rust contrast on
  `metalsupport4b` (`v4_corridor_skulls`) and `km_arena1tower4`
  (`v5_hellmouth`).

## Verification (observed)

All runtime probes ran windowed (`r_fullscreen 0`) on an NVIDIA GeForce RTX
4060 Laptop GPU under isolated writable home paths against retail `pak0`-`pak8`
plus `.tmp/q3dm1-pbr/zz-q3dm1-pbr.pk3` (`280` files, `412.6 MiB`), with
`com_hunkMegs 256`:

- **Win64 HW RT (`.tmp/meson-q3-rtx-x64/fntech3-q3.exe`, `r_rt_mode 1`,
  `r_rt_require 1`, `r_vk_debug_validation 1`, 1280x720, 6 views):**
  - `exitCode 0`, `tracing=ray_tracing_pipeline`, `validationMessages 0`,
    `vuids []`, `fatal []`, elapsed `24.5 s`.
  - **91 materials loaded PBR maps** (23 with `_nh` parallax height, 1 with
    `_emissive` on `plasma`), plus 5 pure 4x glow/raw-albedo assets = all 96
    curated textures active, 0 shader warnings.
  - Per-view mean luma (stock vs. PBR v4, 0-255):
    `v1_courtyard` 64.32 / 61.12 (`mean_abs_diff 8.60`),
    `v2_center_arena` 38.07 / 36.81 (`4.90`),
    `v3_arch_statue` 45.17 / 45.01 (`10.64`),
    `v4_corridor_skulls` 36.71 / 35.88 (`8.74`),
    `v5_hellmouth` 49.38 / 50.47 (`11.19`),
    `v6_medallion_close` 41.44 / 40.10 (`9.45`).
- **Win32 shared client Compute BVH RT (`meson/build/win32-dev/fntech3.exe`,
  `r_rt_mode 1`, 960x540, 2 views):**
  - `exitCode 0`, `tracing=compute`, world BVH built in `19.4 ms`,
    **91 materials loaded PBR maps** (23 `_nh`, 1 `_emissive`), 0 validation
    messages, 0 fatal errors, elapsed `18.25 s`.
- **Win32 shared client Vulkan Raster (`meson/build/win32-dev/fntech3.exe`,
  `r_rt_mode 0`, 960x540, 2 views):**
  - `exitCode 0`, 0 shader errors or unknown-token warnings (`ParseStage`
    cleanly skips PBR material words), 4x PNG albedos render faithfully,
    elapsed `6.08 s`.

## Unrelated pre-existing issue observed

Under `r_vk_debug_validation 1` on Win64 HW RT, `qconsole.log` logs one
non-fatal debug-utils line at startup before map load:
`Vulkan debug-utils error: vkSetDebugUtilsObjectNameEXT(): pNameInfo->objectHandle Invalid VkImageView Object 0x920000000092.`
This occurs independently of the PBR pack (0 Vulkan validation errors reported
by `rtx_probe.py`) and is outside this curation round's scope.
