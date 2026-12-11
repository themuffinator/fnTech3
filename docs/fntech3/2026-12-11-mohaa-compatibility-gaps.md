# Medal of Honor: Allied Assault — Compatibility Gaps Round (2026-12-11)

- **Profile:** `mohaa` (Medal of Honor: Allied Assault 1.00 US)
- **Baseline commit:** `0e007eda` (Windows x86 MSVC 19.44 `/W4 /WX`, `meson/build/win32-dev`)
- **Built binaries verified:**
  - `meson/build/win32-dev/fntech3.exe` (`15,787,520` B, SHA-256 `679c51f0b30b0bc813676c4a70ebf49f42407252df9733b695d793a12e38244f`)
  - `meson/build/win32-dev/fntech3.ded.exe` (`6,006,272` B, SHA-256 `b021dbc75067a56a934f08c528ca05ffd9c5b0b9212f2d37b40f707294f02b78`)
  - `meson/build/win32-dev/fnql_glx_x86.dll` (`2,779,136` B, SHA-256 `f2c55c5b8cc362014868817a2338f2721d55acaf851e8f65193111b44939502c`)
  - `meson/build/win32-dev/fnql_vk_x86.dll` (`4,227,072` B, SHA-256 `117267c87397cd86ece68dc3b9f16e78e16e7450cf97173dcbba25b28bc9ead9`)
- **Retail reference installation (read-only):** `E:\Games\Medal of Honor Allied Assault` (`main/Pak0.pk3`–`Pak5.pk3`, `main/gamex86.dll`, `main/cgamex86.dll`). `MOHAA.exe` is SafeDisc-encrypted and cannot be run or disassembled here; engine contracts are measured in the plain retail DLLs and paks (**Observed**), or reconstructed from OpenMoHAA `ab43a0def6c4feccedae36fdb58c2e007d7e4c35` (**[O]** / **[I]**).
- **Gate status:** **No compatibility gate closes.** All `mohaa` gates remain `PARTIAL` because no retail `MOHAA.exe` peer can run to establish bidirectional packet, demo, or save interoperability.

---

## Gaps Resolved

### 1. Per-Pixel Fence-Mask Collision (`CONTENTS_FENCE`, `SURF_BACKSIDE`, `fenceMaskImage`)
- **Observed on retail 1.00 maps:** 46 of 54 shipped maps contain `CONTENTS_FENCE` (`0x2000`) brushes (7,657 brushes, 16,480 `SURF_BACKSIDE` `0x10000000` sides, 3,654 side equations, 97 unique `fenceMaskImage` entries — 94 uncompressed 32-bit TGAs, 2 24-bit TGAs, and `"ignore"`). 699 fence brushes also carry `CONTENTS_SOLID` (`0x1`), and fence brush sides can reference non-fence shaders such as `textures/common/nodraw` (`fenceMaskImage = "ignore"`).
- **Changes:**
  - `code/qcommon/bsp_mohaa.h`: carries `shaderFenceMasks` (`numShaders * MAX_QPATH`, forced NUL-terminated) in `mohaa_translation_t`.
  - `code/qcommon/cm_mohaa_fence.h`, `code/qcommon/cm_mohaa_fence.c` (added to `meson.build` and `Makefile`): clean-room `.fcm`, `.ftx`, and uncompressed/RLE 32-bit `.tga` decoders with strict bounds/dimension checks and dry-run RLE validation (zero allocation on malformed or uniform-alpha images), per-map hunk cache loading masks only for shaders referenced by sides of `CONTENTS_FENCE` brushes, `"ignore"` (always transparent) and `"nomask"` (solid) handling, and clamped ST sampling (`alpha >= 128` blocks, `< 128` passes).
  - `code/qcommon/cm_load.c`, `code/qcommon/cm_trace.c`, `code/qcommon/cm_local.h`: gated by `cm.mohaaFenceCollision` (true only for `COM_GAME_BSP_MOHAA`), applies per-pixel sampling exclusively when `(brush->contents & MOHAA_CONTENTS_FENCE) && tw->isPoint`, skips brushes when `!(tw->contents & MOHAA_CONTENTS_FENCE)`, and checks both entry (`enterFrac`) and `MOHAA_SURF_BACKSIDE` exit (`leaveFrac` / `leaveFrac2`) **[O]**. Non-MOHAA profiles incur zero overhead and unchanged collision.

### 2. Client-Side Cylinder Trace Parity
- **Change:** `code/client/cl_mohaa_cgame.cpp` (`BoxTrace` and `TransformedBoxTrace`) now forwards `cylinder ? qtrue : qfalse` to `CM_BoxTrace` / `CM_TransformedBoxTrace`, matching `code/server/server_mohaa_world.hpp` and OpenMoHAA's vertical capsule sweep **[O]**.

### 3. `CM_MapTime()`, `FS_FileNewer()`, `Trace.shaderNum`, and `GetShader()`
- **Observed:** `Pak5.pk3` ships 34 prebuilt `.pth` AI pathnode files and 48 of 54 BSPs carry worldspawn `"map_time"`. `gamex86.dll` (`PathSearch::ArchiveLoadNodes`, `0x31034527` / `0x310345a7`) compares `gi.MapTime()` against the `.pth` header and calls `gi.FS_FileNewer(bsp, pth) <= 0`; previously `MapTime()` returned `""`, causing `gamex86.dll` to discard prebuilt `.pth` graphs and rebuild pathnodes on every single-player map load. `cgamex86.dll` (`getchshader`, import 102 `0x3001d3d4`) queries `GetShader(trace.shaderNum)`.
- **Changes:**
  - `code/qcommon/cm_load.c`, `code/qcommon/cm_public.h`: parse worldspawn `"map_time"` once into `cm.mapTime` and expose `CM_MapTime()` and `CM_GetShaderInfo(int shaderNum)`.
  - `code/qcommon/cm_trace.c`, `code/qcommon/cm_local.h`: track winning hit `shaderNum` across brushes, fence sides, patches (`cPatch_t.shaderNum`), and terrain without altering frozen `trace_t` (Invariant 4), exposed via `CM_LastTraceShaderNum()`.
  - `code/qcommon/files.c`, `code/qcommon/qcommon.h`: implement path-contained `FS_FileNewer(source, destination)` comparing loose-file and pak `mtime` across `fs_searchpaths`.
  - `code/server/server_mohaa_world.hpp`, `code/server/server_mohaa_game.hpp`, `code/client/cl_mohaa_cgame.cpp`: wire `MapTime`, `FileNewer`, `GetShader`, and `Trace.shaderNum`.

### 4. Multiplayer Quick-Radio Capture Keys (`CG_CheckCaptureKey`, Export 27)
- **Observed:** `cgamex86.dll` export 27 (`0x30046797`) takes `(int key, qboolean down)` in 1.00 and captures `'1'`–`'9'` while `instamsg_main` is open to issue `dmmessage 0 *%i%i`.
- **Change:** `code/client/cl_keys.cpp` (`CL_KeyDownEvent`) calls `CL_MOHAACGameCheckCaptureKey(key, qtrue)` before `CL_KeyDownBinding` when `Com_GameIsMOHAA() && cgvm` with no active key catcher and `cls.state > CA_DISCONNECTED` (excluding Escape/Console) **[O]**.

### 5. Server Pause Permission (`ge->AllowPaused()`, Export 21)
- **Observed:** `gamex86.dll` export 21 (`0x310d8ce0`) forbids pausing during death and intermission **[O]**.
- **Change:** `code/server/server_mohaa_game.hpp`, `code/server/server.h`, `code/server/sv_main.cpp`: expose `SV_MOHAAAllowPaused()` and unpause/reject pause in `SV_CheckPaused()` when `Com_GameIsMOHAA() && !SV_MOHAAAllowPaused()`.

### 6. Savegame Cvar Archiving, Reset, and Archive Pre-Validation
- **Observed:** `gamex86.dll` `WriteLevel` (`0x310d7203`) iterates `gi.NextCvar(NULL)` and archives cvars with `(var->flags & 0x4000)` (`CVAR_SAVEGAME`), reading `cvar_t` fields at offsets `+0x00..+0x20` (which match fnTech3's Win32 x86 `cvar_s` byte-for-byte; `CVAR_QL_PMOVE_SETTINGS` `0x4000` is never set under `mohaa`). Previously `NextCvar(NULL)` returned `nullptr` and `CvarGet` stripped `0x4000`.
- **Changes:**
  - `code/qcommon/cvar.c`, `code/qcommon/qcommon.h`: expose `Cvar_Next(cvar_t *var)` starting at `cvar_vars` when `var == NULL` and skipping `CVAR_PRIVATE`.
  - `code/server/server_mohaa_game.hpp`: preserve `MOHAA_CVAR_SAVEGAME` (`0x4000`, clearing `CVAR_ARCHIVE`) on `var->flags`, wire `NextCvar` to `Cvar_Next`, and reset `MOHAA_CVAR_SAVEGAME` cvars (excluding `CVAR_ROM | CVAR_INIT | CVAR_NORESTART`) plus `svsTimeFixups` in `SpawnLevel` ahead of `ReadSavedLevel()` / `GE_SpawnEntities` **[O]**.
  - `code/server/server_mohaa_save.hpp`: validate `.sav` archive header (`CSVG` / `MHAA`) and call `GE_LevelArchiveValid` (export 26, loading/unloading game progs cleanly if invoked from the main menu) before tearing down any active session with `SV_SpawnServer`.

### 7. Deferred MOHAA Server `disconnect` Handling
- **Change:** `code/client/cl_cgame.cpp`, `code/client/cl_mohaa_ui.cpp`, `code/client/cl_mohaa.h`: when `Com_GameIsMOHAA()` receives server command `disconnect` inside `cgamex86.dll`'s `GetServerCommand`, log the reason, call `CL_MOHAAUIForceMenuOff(true)`, queue `disconnect;pushmenu disconnected\n` via `Cbuf_InsertText`, and return `qfalse`, avoiding a `Com_Error(ERR_SERVERDISCONNECT)` `longjmp` across active retail C++ DLL frames **[O]**.

### 8. Client-Game Message (CGM) Mid-Message Overflow Rollback & Snapshot Cluster Walk
- **Changes (`code/server/server_mohaa_net.hpp`):**
  - Save per-client `cgmStartSize` / `cgmStartTypesUsed` at transaction start (`CGMStart` and receiver-selection helpers) and roll back partial payload + clear `cgmReceive` if `kCgmDataSize` or `kCgmDatatypesSize` overflows mid-message, closing the open CGM rollback gap recorded on 2026-10-02.
  - Fix attached-entity cluster lookup (`svEnt->numClusters` -> `svCheckEnt->numClusters`) so child entities attached via `ent->s.parent` inherit their parent's cluster list even when the child itself is unlinked.

### 9. Localization Table (`global/localization*.txt`, `LV_ConvertString`)
- **Changes:**
  - `code/compat/mohaa_localization.hpp`, `code/mohaa/mohaa_engine.cpp`, `code/mohaa/mohaa_tiki.h`: clean-room parser and `ConvertString` matcher supporting `//` and `/* */` comments, first-wins duplicate resolution, leading/trailing ASCII control byte preservation, whitespace-normalized matching, 0/1/2 `&&&` placeholder substitution, static buffer ring, and overflow fallback.
  - Wired into `server_mohaa_game.hpp` (slot 6), `cl_mohaa_cgame.cpp` (slot 8 and `CL_MOHAADrawViewPrint`), and `cl_mohaa_ui.cpp` (honoring `.urc` `dontlocalize` on widget titles and localizing HUD message box lines).

### 10. Additive Screen Fades (`STAT_ADDFADE`) and Renderer Portal Visibility (Invariant 11)
- **Changes:**
  - `code/client/client.h`, `code/client/cl_main.cpp`, `code/client/cl_mohaa_ui.cpp`, `code/client/cl_mohaa.cpp`: register `cls.additiveWhiteShader = CL_MOHAAWhiteAdditive()` once per renderer start using the existing internal `<aliceAdditiveWhite>` shader (`GLS_DEPTHTEST_DISABLE | GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE`, `tr.whiteImage`) in both GLx and Vulkan (raster and RT), eliminating per-frame `RegisterShaderNoMip("white")` lookups and missing `textures/sprites/white.tga` checkerboard flashes on additive fades (pre-scaled `ps->blend[0..2]` verified in OpenMoHAA `fgame/player.cpp:6314-6319` **[O]**).
  - `code/renderer/tr_mohaa.c`, `code/renderervk/tr_mohaa.c`: enforce `MOHAA_RF_SHADOW_PLANE` (`1<<20`) and `MOHAA_RF_WRAP_FRAMES` (`1<<21`) in `R_MOHAAEntityInView` on non-sky portal and main views, and exclude portal-only `MOHAA_RF_SHADOW_PLANE` entities from main-view Vulkan RT tracing (`R_MOHAATraceable`).
  - **Invariant 11 note:** All presentation paths keep fnTech3's shared GLx, Vulkan raster, and Vulkan RT pipelines, audio spatializer/OpenAL pipeline, and engine-owned UI scaling (`ui_hudScale`) enabled by default; no retail presentation fallback overrides them.

### 11. Audio Test Fixture Repair
- Repaired `tests/rtcw_music_fixture.py` (`AudioVoiceQueue.h` / `VoiceSourceGain` alignment) and `tests/rtcw_mix_fixture.py` (`S_MutedByWindowState` stub), restoring `tests/mohaa_sound_fade_tests.py` (6/6 passing) and all dependent RTCW/ET/JKA/JK2/STVEF audio tests.

---

## Verification Evidence

### Automated Tests
- `tests/mohaa_fence_mask_tests.py`: PASS — BSP v19 `shaderFenceMasks` translation (including unterminated 64-byte strings), `.fcm`/`.ftx`/uncompressed & RLE 32-bit `.tga` decoders, malformed/truncated input bounds, ST sampler wrap/edge/`NaN`/`ignore`/`nomask`, plus live decode of all 94 retail 32-bit fence TGAs from `Pak0.pk3`–`Pak5.pk3`.
- `tests/mohaa_localization_tests.py`: PASS — comments, duplicates, malformed recovery, control-byte preservation, whitespace normalization, 1/2 `&&&` placeholders, >1024-byte overflow fallback, and full parse of retail `global/localization.txt` (500 unique entries, including the hard-drive message punctuation mapping).
- `tests/mohaa_compat_gaps_tests.py`: PASS — contract checks across collision, client/server adapters, savegames, pause, capture keys, deferred disconnect, cluster walk, and compiled truth-table execution of `R_MOHAAEntityInView` for both GLx and Vulkan renderers.
- `tests/mohaa_cgm_framing_tests.py`: PASS — existing framing/capacity checks plus new `test_mid_message_overflow_rolls_back_without_partial_payload` covering data-size and datatype-table rollback on empty and populated queues.
- `tests/mohaa_white_shader_tests.py`, `tests/mohaa_shader_gaps_tests.py`, `tests/mohaa_sound_fade_tests.py`: PASS.
- All 31 `tests/*mohaa*_tests.py` + `tests/rtcw_music_tests.py` + 10 cross-profile non-regression suites (`untrusted_asset_bounds`, `collision_model_parity_source`, `alice_renderer_parity`, `audio_stream_lifecycle`, `wolfenstein_openal_voice`, `rtcw_loop_audio`, `rtcw_entity_stream`, `rtcw_one_shot`, `client_cvar_compat_source`, `server_cvar_compat_source`): **42/42 PASS**.

### Live Windowed Runtime Probes (`+set r_fullscreen 0`, Isolated `.agents/temp/` Homes, Engine `screenshotPNG`)
1. **GLx `m1l1` + savegame (`exit=0`, 10.0s):** loaded 500 localization entries; 0 `.pth` pathnode rebuilds (reused retail `Pak5.pk3` `maps/m1l1.pth` via `CM_MapTime()`/`FS_FileNewer()`); 0 `textures/sprites/white.tga` warnings; `getchshader` returned `Shader: textures/algiers/grndset_2af_noshd`; wrote `probetest.sav` (169,054 B), `probetest.ssv` (284 B), `probetest.tga` (196,626 B), and `mohaa_glx_m1l1.png`.
2. **GLx `m1l1` corrupt-save refusal + valid loadgame (`exit=0`, 11.7s):** `loadgame corrupt` printed `Savegame 'corrupt' is invalid or corrupt.` without dropping the active session; `loadgame probetest` restored `m1l1` cleanly and captured `mohaa_glx_m1l1_loaded.png` with 0 pathnode rebuilds.
3. **Vulkan raster `DM/mohdm1` (`exit=0`, 7.3s):** loaded 500 localization entries; captured `mohaa_vk_mohdm1.png` cleanly.
4. **Vulkan RT compute `m1l1` (`+set r_rt_mode 1`, `exit=0`, 14.5s):** built compute world BVH (334,340 nodes over 549,248 triangles in 242.4 ms), 0 pathnode rebuilds, 0 `white.tga` warnings, captured `mohaa_vkrt_m1l1.png`.
5. **GLx `m3l1a` (`exit=0`, 11.8s):** 0 pathnode rebuilds, 0 `white.tga` warnings, 0 `MAX_DRAWIMAGES`, clean autosave (`m3l1a0000`).
6. **Dedicated server (`fntech3.ded.exe` on `DM/mohdm1`) + loopback client + RCON `kick UnnamedSoldier`:** client joined (`CL_InitCGame: 1.95 seconds`, `UnnamedSoldier has entered the battle`, captured `mohaa_mp_connected.png`), received server `disconnect "was kicked"`, printed `Server disconnected - was kicked` with 0 `Unknown client game command` and 0 `ERR_SERVERDISCONNECT` crash/longjmp inside `cgamex86.dll`, and cleanly returned to MOHAA menus (`exit=0` in GLx probe; clean menu reload observed in Vulkan probe).

### Follow-Up Resolved: GLx `nextBundle` Static-VBO Black World Surfaces (`8eb9b2b7` -> follow-up)
- **Root cause (Observed):** In `DM/mohdm1`, 27 of 86 unique shaders (1,186 of 6,163 map surfaces — including `textures/mohtest/flrwood1_rep`, `flrwood2`, `wlppr_tan`, `platestonedrktn`, `brickstreet1`, `balcny_rail_set1`) use Ritual/MOHAA `nextBundle` stages (656 `$lightmap` and 90 dual-texture `nextBundle` stages across MOHAA, plus 58 in F.A.K.K.2). `R_AliceEndStage()` populates `bundle[1]`, sets `mtEnv = GL_MODULATE`, and sets `tessFlags |= TESS_ST1` during `ParseStage()`. GLx's `FinishShader()` (`code/renderer/tr_shader.c`) then unconditionally reset `stages[i].tessFlags = TESS_ST0` before `CollapseMultitexture()`, wiping `TESS_ST1` on `nextBundle` stages (which skip `CollapseMultitexture()`). Consequently `code/renderer/tr_vbo.c` omitted ST1 from `svarsSize`, left `tex_offset[1] == 0`, skipped `R_ComputeTexCoords(1, ...)`, and bound byte 0 of the world VBO as lightmap UVs at draw time, sampling black lightmap borders.
- **Changes:**
  - `code/renderer/tr_shader.c`: preserve `TESS_ST1` when `stages[i].mtEnv` is set in `FinishShader()` (`stages[i].tessFlags = TESS_ST0 | ( stages[i].mtEnv ? TESS_ST1 : 0 )`).
  - `code/renderer/tr_shader.c`, `code/renderervk/tr_shader.c`: clear `stages[0].mtEnv`, `stages[0].bundle[1]`, and `shader.multitextureEnv` in `VertexLightingCollapse()`, and guard the whiteimage+filter collapse rules with `!stages[0].mtEnv` / `!stages[1].mtEnv`.
  - `tests/glx_nextbundle_vbo_tests.py`: source contract and compiled C execution tests verifying `TESS_ST1` preservation, static VBO ST1 allocation/offset layout, and collapse guards.
- **Verification (`.tmp/runtime/mohaa-glx-after`, `fnql_glx_x86.dll` `2,780,160` B SHA-256 `f3cc630c73bdec5bbca96a42e853800b9184f621b4bd5b7c3ccc5180405981c7`, `fnql_vk_x86.dll` `4,227,072` B SHA-256 `d46fb641fa0e32b52c60b8067c0a47e8f7eff8ea3b841e5d661382544f8a3fab`):**
  - Matched-view windowed `DM/mohdm1` captures (`1280x720`, `screenshotPNG`, excluding HUD compass/health region) compared GLx before vs after against Vulkan raster:
    - `room` (`1104 676 384`, yaw `135`): MAE vs Vulkan `32.63 -> 0.51`, pure-black pixels `67.47% -> 0.03%` (Vulkan `0.00%`).
    - `stone` (`816 792 384`, pitch `12` yaw `225`): MAE vs Vulkan `8.23 -> 2.80`, pure-black pixels `11.85% -> 0.01%` (Vulkan `0.00%`).
    - `street` (`-264 1416 96`, pitch `10` yaw `315`): MAE vs Vulkan `6.15 -> 0.72`, pure-black pixels `25.24% -> 0.08%` (Vulkan `0.04%`).
  - Automated suites: `tests/glx_nextbundle_vbo_tests.py`, `tests/alice_shader_parse_tests.py`, `tests/lightmap_parity_source_tests.py`, `tests/renderer_contract_source_tests.py`, `tests/multitexture_alpha_test_tests.py`, `tests/model_shader_tests.py`, `tests/q3_ihv_model_lighting_tests.py`, and all 31 `tests/*mohaa*_tests.py` PASS. No gate closes.
