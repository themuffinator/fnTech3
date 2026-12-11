# Elite Force compatibility gaps follow-up, 2026-12-11

This round resolves five remaining engine- and test-level compatibility gaps
for Star Trek: Voyager - Elite Force (`stvef-sp` and `stvef-mp`) discovered by
auditing the open Elite Force gates, disassembling the retail modules in the
read-only installation at `E:\Games\Star Trek Voyager Elite Force`, and running
live windowed 1280x720 probes. The machine-readable companion is
[2026-12-11-stvef-compat-gaps.json](2026-12-11-stvef-compat-gaps.json).

Evidence levels: Source, Unit, Fixture, Build, Live subset. No compatibility
gate closes: the remaining partial gates still hold open for physical input
devices, live menu-driven internet browser traversal, subjective audio and
language listening checks, additional retail installations, and verifying a
public fnTech3 server listing on `efmaster.tjps.eu`.

## Observed retail behavior vs. prior engine behavior

### 1. Widescreen menu aspect (`cl_menuAspect`) and SP `DrawStretchRaw`

Observed in the retail modules:

- `efuix86.dll` (`UI_Init` `0x4000619d..0x400061fa`, `UI_AdjustFrom640`
  `0x40006340`, `DrawStretchRaw` caller `0x400122c4..0x40012305`) computes
  `xscale = vidWidth / 640.0f` and `yscale = vidHeight / 480.0f` with no 4:3
  horizontal bias (`biasX = 0`), submitting already-stretched framebuffer
  coordinates for all 2D pictures, 3D model scenes, and 256x256 save preview
  thumbnails.
- Holomatch's `BaseEF/pak2.pk3` `vm/ui.qvm` (`UI_Init` instructions
  `6620..6676`) computes `uis.yscale = vidHeight / 480.0f` and
  `uis.xscale = vidWidth / 640.0f` with no `biasX`, likewise submitting
  already-stretched framebuffer pixels.
- Both UIs move their virtual cursor in `0..640 x 0..480` using relative mouse
  deltas (`efuix86.dll` `UI_MouseEvent` `0x40005c30`) and draw the cursor via
  `R_DrawStretchPic`, so cursor rendering and hitboxes stay aligned in both
  `cl_menuAspect` modes.

Prior engine behavior:

- `CL_UIAdjustStretchPic` and `CL_UIAdjustRefdef` (`code/client/cl_ui.cpp`)
  assumed the Quake III 1.32 / Quake Live centered-4:3 `biasX` convention.
- On a 1280x720 window with the default `cl_menuAspect 0`, both SP and
  Holomatch menus were stretched a second time to 1706 pixels wide
  (`-213..1493`), clipping ~213 pixels off both left and right edges (cropping
  `"HOLOMATCH"` to `"MATCH"` and `"HOLODECK 1"` to `"HO"` in baseline captures).
- With `cl_menuAspect 1`, both functions returned early, leaving SP and
  Holomatch menus stretched full-width 16:9 instead of centered 4:3.
- `CL_STVEFSPUIDrawStretchRaw` (`code/client/client_stvef_sp_ui.hpp`) applied
  no menu aspect adjustment, so SP Load/Save thumbnails did not track
  `cl_menuAspect 1`.

Resolution:

- Added `CL_UIAdjustStretchedPic` and `CL_UIAdjustStretchedRect` in
  `code/client/cl_ui.cpp`, leaving coordinates unchanged when `cl_menuAspect 0`
  and unstretching back to virtual `640x480` into the centered 4:3 frame
  (`cls.scale`, `cls.biasX`, `cls.biasY`) when `cl_menuAspect 1` (covering
  4:3, 16:9, 21:9, and 5:4 letterboxing, with overflow bounds checks).
- Routed `Com_GameIsSTVEF()` through `CL_UIAdjustStretchedPic` in
  `UI_R_DRAWSTRETCHPIC` and `CL_UIAdjustVirtualRefdef` in `UI_R_RENDERSCENE`,
  and updated `CL_STVEFSPUIDrawStretchPic`, `CL_STVEFSPUIRenderScene`, and
  `CL_STVEFSPUIDrawStretchRaw` in `code/client/client_stvef_sp_ui.hpp`.
- Non-STVEF profiles keep their existing Q3/QL/JKA/JK2 paths unchanged.
- Verified with compiled unit checks under normal and `-O2 -ffast-math` builds
  (`tests/ui_viewport_tests.py`, `tests/stvef_sp_raw_image_tests.py`) and live
  1280x720 windowed engine `screenshotPNG` captures for both `stvef-sp` and
  `stvef-mp` (`cl_menuAspect 0` and `1`, Vulkan and GLx).

### 2. Holomatch `globalservers` master indexing, IPv6 game name, and `fs_restrict`

Observed in the retail binaries (correcting the earlier note in
`docs/fntech3/2026-10-24-stvef-playability.md` that `vm/ui.qvm` sent 1-based
`globalservers N 24`):

- `BaseEF/pak2.pk3` `vm/ui.qvm` `ArenaServers_DoRefresh` (instructions
  `61643..61770`) subtracts 1 (`CONST 1; SUB` at `61658..61659`) from
  `g_servertype` (`1..5` for `INTERNET1..INTERNET5`) and issues
  `globalservers 0 24 ...` through `globalservers 4 24 ...`.
- `stvoyHM.exe` 1.20 `CL_GlobalServers_f` (`0x4101d0`) prints
  `"usage: globalservers <master# 0-4> <protocol> [keywords]\n"` (`0x4c2ca8`),
  increments the 0-based index (`inc esi` at `0x41021b`) to read
  `sv_master1..sv_master5`, defaults port to `27953`, and appends `" demo"`
  (`0x4c2c58`) when `Cvar_VariableValue("fs_restrict") != 0` (`0x4102b4`).

Prior engine behavior:

- `CL_GlobalServers_f` (`code/client/cl_main.cpp`) used ioquake3 2017's 1-based
  numbering (`0` = all masters, `1..5` = `sv_master1..sv_master5`). Selecting
  `INTERNET2` (`efmaster.tjps.eu`) in Holomatch's UI therefore sent
  `globalservers 1 24`, querying the dead Raven `sv_master1` instead of
  `sv_master2`, and `sv_master5` was unreachable from the menu.
- IPv6 `getserversExt` queries sent hardcoded `Quake3Arena` instead of
  `Com_GameHeartbeatName()` (`STEF1`).

Resolution:

- Scoped `Com_GameIsSTVEFMP()` in `CL_GlobalServers_f` to accept retail's
  0-based `<master# 0-4>` mapping directly to `sv_master1..sv_master5`, print
  the `0-4` usage on out-of-range indices, append `" demo"` when `fs_restrict`
  is non-zero, and name `Com_GameHeartbeatName()` (`STEF1`) in IPv6
  `getserversExt` requests. Other profiles retain ioquake3's `0` = all and
  `1..5` = `sv_master1..sv_master5` behavior.
- Updated `scripts/probe_legacy_discovery.py` to query master `0` for
  `stvef-mp`.
- Verified with compiled production tests (`tests/stvef_master_list_tests.py`,
  `tests/legacy_server_discovery_tests.py`) and a live loopback UDP run against
  two distinct mock masters (`globalservers 0 24 full empty` hit `sv_master1`
  and parsed 1 server; `globalservers 1 24 full empty` hit `sv_master2` and
  parsed 2 servers; `globalservers 5 24` printed the `0-4` usage and sent
  nothing).

### 3. Elite Force `joy_xbutton` and `joy_ybutton` in SDL3 and native Linux

Prior engine behavior:

- Only the Windows WinMM producer (`code/win32/win_input.cpp`) registered and
  honoured Elite Force's `"X axis as button"` (`joy_xbutton`, default `1`) and
  `"Y axis as button"` (`joy_ybutton`, default `0`) switches. The SDL3 backend
  (`code/sdl/sdl_input.cpp`) and native Linux joystick backend
  (`code/unix/linux_glimp.cpp`, `code/unix/linux_joystick.cpp`) ignored both
  switches.

Resolution:

- Registered `joy_xbutton` (`"1"`, `CVAR_ARCHIVE`) and `joy_ybutton` (`"0"`,
  `CVAR_ARCHIVE`) under `Com_GameIsSTVEF()` in `code/sdl/sdl_input.cpp` and
  `code/unix/linux_glimp.cpp` (clearing both to `NULL` for other profiles).
- Implemented `IN_JoyEliteForceAxisEnabled` / `IN_JoyEliteForceAxis` in
  `code/sdl/sdl_input.cpp` (both `IN_GamepadMove` for SDL3 gamepads and raw
  `IN_JoyMove` when `!in_joystickUseAnalog->integer`) and
  `IN_JoyEliteForceAxisEnabled` / `IN_JoyEliteForceAxes` in
  `code/unix/linux_joystick.cpp`, using `fnql::input::EliteForceJoystickAxis`
  to queue `SE_JOYSTICK_AXIS` on `AXIS_SIDE` / `AXIS_FORWARD` in place of
  digital arrow keys while held, queueing `0` once on rest, threshold `1.0`,
  or live switch toggle back to `1`, and resetting cleanly on input reset.
- Verified with compiled fake-SDL3 and Linux producer harnesses
  (`tests/sdl_joystick_tests.py`, `-Wall -Werror`) and source contract checks
  (`tests/input_system_source_tests.py`). Physical controller hardware was not
  tested.

### 4. Case-insensitive retail `BaseEF/` directory probing and mounting

Observed:

- Retail CD and GOG Elite Force installations name their base folder `BaseEF`
  (capital `B`), whereas `code/qcommon/game_profile.cpp` defines
  `baseGame = "baseEF"`.
- On case-sensitive filesystems (Linux), literal `root / "baseEF" / "pak0.pk3"`
  probing and `FS_AddGameDirectoryInternal` directory scans missed an unrenamed
  `BaseEF/` folder.

Resolution:

- Added `ResolveCaseInsensitiveEntry` in `code/qcommon/game_profile.cpp` (exact
  match first without scanning; unique case-insensitive directory/file fallback
  otherwise) used by `Com_ProbeGameProfileMarkers`.
- Added `FS_ResolveGameDirOnDisk` and `directory_t::osGamedir` in
  `code/qcommon/files.c` so `FS_AddGameDirectoryInternal` and
  `FS_BuildSearchPathOSPath` open a unique case-variant directory (e.g.
  `BaseEF`) on disk while preserving canonical `baseEF` in `dir->gamedir`,
  `fs_gamedir`, `pak->pakGamename`, pure pak lists, and `sv_referencedPakNames`.
- Verified with compiled tests (`tests/profile_marker_filesystem_tests.py`,
  `tests/workshop_source_tests.py`, and native `fntech3_game_profiles`).

### 5. Repaired STVEF/Raven automated regression tests

Three automated suites had drifted behind recent upstream FnQL/engine helper
signatures and failed to compile:

- `tests/stvef_sp_cadence_tests.py`: added stubs for
  `SV_ExecutePendingAdminCommands`, `SV_SteamPublishServerInfo`,
  `Com_GameIsMOHAA`, and `SV_MOHAAAllowPaused`.
- `tests/stvef_sp_snapshot_tests.py`: updated `SV_AddAudioReachableEntities`
  stub to its 5-parameter signature and added `SnapshotGameVisibility`,
  `SV_SnapshotSingleClientNum`, and `SV_GameSnapshotVisibility` stubs ahead of
  extracted snapshot helpers.
- `tests/legacy_server_discovery_tests.py` (`test_raven_console_chat_is_svsay`):
  added `MAX_CLIENTS` and `SV_GameQueryExportsAvailable` stubs for
  `SV_ConSvSay_f`.

## FnQ3/FnQL feature adoption (invariant 11)

Both Elite Force modes continue to present through fnTech3's shared systems:

- **Rendering & widescreen:** `r_fovCorrection`, `cl_hudAspect`,
  `cl_menuAspect` (now working accurately for both stretched `0` and centered
  4:3 `1` on 2D widgets, 3D menu viewports, and SP `DrawStretchRaw` previews),
  `cl_menuBlur`, `cl_cinematicAspect`, GLx, Vulkan raster, and Vulkan compute
  path tracing (`r_rt_mode 1`, `r_rt_backend 2`, verified live on `voy2` and
  `hm_borg1`).
- **Input:** shared `fnql::input` deadzone/axis contracts now covering WinMM,
  SDL3 (gamepad + raw joystick), and native Linux joystick backends.
- **Audio:** unchanged from prior records (OpenAL spatial audio, occlusion,
  EFX zones, HRTF, with retail `linear_clamped` and legacy mixer options
  retained).

## Verification summary

- **Base commit:** `8eb9b2b7e84be57b8aff45cc89d889332a6c34c1`
- **Build:** Win32 x86 MSVC (`/W4 /WX`, zero warnings/errors). Because a
  parallel Alice probe was actively holding `meson/build/win32-dev/fntech3.exe`
  open, the freshly compiled `meson/build/win32-dev` object files were linked
  into `.tmp/runtime/stvef-compat-after3/fntech3.exe` (SHA-256
  `74E761271314DC3C15F4CDE5D60EEA3CABD3F34701056E3B0CC04073E052693D`) alongside
  `fnql_glx_x86.dll` (`F2C55C5B...`) and `fnql_vk_x86.dll` (`D46FB641...`);
  `fntech3.ded.exe` compiled and linked cleanly in `meson/build/win32-dev`.
- **Automated suites:**
  - All 43 `tests/*stvef*tests.py`: 167/167 OK.
  - 11 native Meson tests (`fntech3_game_profiles`, `fntech3_stvef_*`,
    `fnql_input_compat`, `fntech3_rtx_mdr_geometry`, `fntech3_runtime_mdr`,
    `fntech3_demo_wire_profile`): 11/11 OK.
  - `ui_viewport_tests`, `sdl_joystick_tests`, `winmm_joystick_tests`,
    `input_system_source_tests`, `legacy_server_discovery_tests`,
    `profile_marker_filesystem_tests`, `workshop_source_tests`,
    `jka_render_host_tests`, `render_record_adapter_tests`,
    `jk2_ui_render_tests`, `launch_and_transition_source_tests`: all OK.
- **Live windowed probes (`1280x720`, `r_fullscreen 0`, isolated homes under
  `.agents/temp/stvef-after/`):**
  - `stvef-sp` and `stvef-mp` main menus verified visually at `cl_menuAspect 0`
    (full 16:9, zero edge clipping) and `cl_menuAspect 1` (centered 4:3 with
    160 px pillarboxes) on Vulkan and GLx.
  - Live loopback `globalservers 0/1/5` against two local mock masters verified
    `sv_master1` (1 server parsed), `sv_master2` (2 servers parsed), and `0-4`
    usage rejection.
  - `stvef-sp` `voy2` and `stvef-mp` `hm_borg1` verified visually on GLx and
    Vulkan RT compute (`r_rt_mode 1`, `r_rt_backend 2`, exit 0).
  - Read-only retail installation `E:\Games\Star Trek Voyager Elite Force`
    verified unchanged before and after all runs.
