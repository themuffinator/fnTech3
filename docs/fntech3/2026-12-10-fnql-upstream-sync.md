# FnQL upstream review through 6c6ed7c

The previous upstream review ([record](2026-11-03-fnql-upstream-sync.md))
covered FnQL through `c919ae7` (equivalent to `bf3f25b` in FnQL's current
rewritten history). Between `bf3f25b` and `6c6ed7c` (2026-12-07), FnQL gained
62 commits. This record lists every commit in that range, whether it was
ported or deferred, how each ported change is scoped across fnTech3's sixteen
profiles, and what was observed in this tree.

Everything ported is a reference port of FnQL's own GPL-2.0-or-later text into
this GPL-2.0-or-later tree; retail executable addresses quoted in comments come
from FnQL's observations and were not re-measured here.

Note on FnQL history SHAs: FnQL rewrote history after the earlier sync record
was written (`fce44fe` -> `077aafd` and `c919ae7` -> `bf3f25b`); those earlier
references in `AGENTS.md` and `2026-11-03-fnql-upstream-sync.md` are left
untouched as historical records.

## Ported

| FnQL commit(s) | Change | fnTech3 scope |
| --- | --- | --- |
| `bfae29d`, `6c6ed7c` | Vulkan renderer robustness and descriptor lifetime hardening: drop pooled descriptor handles before resetting the pool and always bind full layouts (`vk_reset_descriptor_pool`, `vk_update_descriptor_set`); validate swapchain image index bounds, command-buffer wait/submit fault handling, non-finite sky/flare bounds, image upload limits, and menu-blur capture bounds | `renderervk` (including unified Vulkan RT), every profile |
| `5c87965` | Snapshot history rollover safety (`code/client/snapshot_history.hpp`), stale snapshot rejection, malformed entity ordering guards, and initial headless launch boundaries (`Com_IsHeadless()` / `Com_IsWindowless()`) across Win32, X11, and SDL | All profiles |
| `891d900` | Keep X11 extension libraries (`libXxf86dga`, `libXrandr`, `libXxf86vm`) loaded until the X11 `Display` is closed so extension close callbacks never jump into unmapped text | Linux native X11 client, all profiles |
| `fdacc16` | Update `subprojects/zlib.wrap` to zlib 1.3.2 from its GitHub release | All profiles / Meson fallback builds |
| `2cfb14a`, `72ad872` | 64-bit / multi-architecture dedicated-server portability (`x86_64`, `aarch64`, `armv7l`, `ppc64le`, `ppc64`), PowerPC VM macro/endian guards, and platform safety checks | Engine portability, all profiles (Win32 x86 remains the shared retail client boundary) |
| `417c402` | Compute only the IQM joint matrices needed for a tag lookup (`R_ComputeIQMJointMatrix`) | GL (`renderer`) and Vulkan (`renderervk`), all profiles |
| `765921b` | Whole-engine audit hardening (Huffman, filesystem, VM, CM/BSP/model bounds, cinematic/UI/cgame/WebUI/Steam/ZMQ/server/Win32/Unix/SDL checks, release `NDEBUG`, `scripts/release.py` `display_path` for external `--output-dir`, `glx-verification.yml` `shell: bash` with `pipefail`). Note: `tr_font_stash.c` and `tr_image_tga.c` audit hunks landed alongside `4deb4cb6`; `snd_codec_ogg.cpp`, `snd_codec_wav.cpp`, `AudioSystemBackend.inl`, `bsp_v43.h`, `win_shared.cpp`, and `scripts/root_archive.py` already held equivalent or stricter hardening in fnTech3 | All profiles (engine-wide hardening) |
| `f7a481a` | Retail UI `ExecuteText` native import bridge stack-preservation fix (`cl_ui.cpp`) | `ql` native UI only |
| `cff57df` | Retail `qagame` query export bridge (`SV_GameQueryExportsAvailable`, snapshot visibility order, `rcon` forwarding exemption for QL native modules) | `ql` native `qagame` only; non-QL profiles keep their own command and snapshot rules |
| `4608ad6` | Retail player hit-profile (`SURFACE_HEAD` / `CM_HeadCapsuleCheck` headshot box on point traces) | `ql` only (`Com_GameIsQuakeLive()` gate in `cm_trace.c`); verified with both QL and non-QL tests in `collision_capsule_trace_tests.c` |
| `d65f138` | Exchange Quake Live's expanded `aas_entityinfo_t` / botlib entity layout with native `qagame` (`be_aas.h`, `botlib.h`, `be_aas_entity.cpp`, `sv_game.cpp`, `server_wolfet_botlib.hpp`) | `ql` native `qagame` only; WolfET and other profiles retain their own botlib layouts |
| `d18a5b7` | Bidirectional retail Quake Live join-path fixes: 32,768-byte `NETCHAN_WIRE_QL_RETAIL` message limit (`netchan_profile.h` / `protocol_contract.hpp`, while legacy Q3 keeps 16,384 and Alice/JKA/MOHAA keep 49,152), repeated-connect `connectResponse` resend without slot teardown, chat-only broadcasts to `CS_PRIMED` protocol-91 clients, retail `SV_FinalMessage` & pure-drop wording for protocol 91, Steam rule republishing on `CVAR_SERVERINFO` change, retail fixed-column `SV_StatusRetail` for QL native modules, Workshop download packet pacing, protocol-91 no-in-band-download warning when `sv_allowDownload` is absent, and QL `color1`/`color2`/`teamtask` defaults. Note: fnTech3 keeps its own `SV_ServerTypeDropsPacket`/`SV_ServerTypeRefusesChallenge` and `SVC_Status`/`SVC_Info` rules pinned by `tests/ql_server_type_tests.py` | `ql` / `NETCHAN_WIRE_QL_RETAIL` only |
| `13038cb` | Isolate Steam-less human player identities via per-connection anonymous SteamID64 values (`code/server/game_identity.hpp`, `SV_AssignClientGameIdentity`, `SV_ClientGameSteamId`), keeping server-assigned `NA_BOT` slots at `0` | `ql` native `qagame` SteamID query (slot 200) |
| `a487e82`, `803ca90`, `810e132` | Reuse protocol-91 UDP endpoint slots after a client restart and end the previous Steam auth ticket session before same-endpoint reauthentication | `ql` / protocol 91 only |
| `8c66ac7` | Windowless client mode (`com_headless 2` / `Com_IsWindowless()`, `FNTECH3_HEADLESS` / `FNQL_HEADLESS`) and retail UI cvar write policy (`code/qcommon/cvar_ui_policy.h`, `Cvar_SetFromUI`, `Cvar_SetValueFromUI`) | Windowless mode: all profiles; `Cvar_SetFromUI` / `Cvar_SetValueFromUI`: `ql` native UI and native cgame only |
| `57f081f`, `debc7c8` | Retail bounded-cvar validation (`code/qcommon/cvar_retail_bounds.h`, `CV_RETAIL_BOUNDED`, `Cvar_ParseIntegerRetail`) so `com_maxfps "250x"` lifts the frame cap under Quake Live while `com_maxfps` retains the engine `[0, 1000]` range across cgame registration and in `fnql-settings.js` | `ql` only (`Com_GameIsQuakeLive()` gates `CV_RETAIL_BOUNDED` on `com_maxfps` and `Cvar_IntegerValue`; all other profiles keep `CV_INTEGER` and `atoi`) |
| `828ce21` | OpenAL incoming Steam voice at retail loudness (`VoiceSourceGain`, `AL_MAX_GAIN` query via `alGetSourcef`, `ScalePCM16` fallback when a runtime caps source gain at `1.0`) | OpenAL remote-voice lanes (used by Steam voice in `ql`; `openal_loopback_tests.cpp` updated for `alGetSourcef`) |
| `17df3b8` | `com_steamRepairActiveProcess` cvar to control the Steam provider's active-process PID repair | Steam provider (`fnql_steam.cpp`) |
| `1ab327e` | One-way read-only import of retail `<profile>/baseq3/` configs (`FS_ResolveProfileConfig`, `FS_ProfileConfigExists`) on first launch when fnTech3's own profile config is absent, never for dedicated servers | `ql` client only (`Com_GameIsQuakeLive()` gate) |
| `40553db` | Remaining retail parity audit fixes: `arena` command and `.sp_arena` parser (`code/server/arena_script.hpp`), `cvarMult`/`clearcvar`/`listcvars`/`listcmds`, QL-gated `writeClientConfig`/`postprocess_restart`/`cg_autoAction`/`cg_autoHop`/`s_announcerVolume`, `com_allowConsole` & `con_height`, `s_muteBackground` / `S_MutedByWindowState()`, `in_mouseMode`, WebUI lobby events (`lobby.error`, `lobby.<id>.left`, `num_players`, `max_players`, `lobby_autoconnect`, `connect_lobby`, `CVAR_CHEAT` guard, restored settings rows), retail Steam game-server identity (`1069`, `Quake Live`, `SteamGameDescription`, `g_needpass`, `SV_FactoryActiveTags`), QL optional kick reason & `SV_ConSay_f` native format, QL rate-limited OOB `disconnect` on stray sequenced packets, and clearing `drop->rageQuit` in `SV_DropClient` | Engine-wide for general console/audio/input helpers (`cvarMult`, `clearcvar`, `listcvars`, `listcmds`, `com_allowConsole`, `con_height`, `s_muteBackground`, `in_mouseMode`); strictly `ql`-gated for QL-specific commands, cvars, Steam identity, kick/say formatting, and stray-packet `disconnect` |
| `8c18bf3` | Walk resolved artifact root in `scripts/release.py` (`copy_release_artifact_contents`) so MSYS2 Python slash spelling matches `relative_to` | Release packaging tooling |
| `90b36a9`, `cd4e0d6` | Join wrapped continuation lines in `scripts/changelog.py`, publish `Unreleased` queue whole in `scripts/manual_release.py` (omitting FnQL-game details), and shallow-clone-safe `tests/release_notes_tests.py` | Release notes tooling |
| `888c62e` (tooling part) | PE imported-function parser (`scripts/windows_pe.py`) and `--require-import` gate (`scripts/check_windows_runtime_deps.py`), wired to `fntech3.exe=winmm.dll!joyGetPosEx` in `.github/workflows/release.yml` (`USE_JOYSTICK` was already enabled in fnTech3's build files) | Windows CI / release packaging |
| `27504dd` | Public DNS fallback (`FNQL_APT_DNS_FALLBACK`) and `Acquire::Retries=3` before `apt-get` in `.github/workflows/{release,linux-verification,glx-verification}.yml` | Linux CI workflows |
| `d9cf178` | Gate weekly scheduled `glx-runtime-sweep` on declared self-hosted runner labels in `.github/workflows/glx-verification.yml` | GLx verification workflow |
| `7d907a7` | Make `.github/scripts/issue_triage.py` `excerpt()` tolerate missing files and omit empty sections while retaining fnTech3's `docs/fntech3/ARCHITECTURE.md` and `docs/GAMES.md` paths | Issue triage script |

## Not ported

- `5c17f78`, `07dd07e`, `bd483db`, `1797df5`, `619150a`, `c3c1977`, `31bbff4`,
  `d214762`, `dd1b924`, `7f44f3b`, `7a58787`, `9a0d582`, `15b040b`, `28e575d`:
  clean-room `FnQL-game` companion module hosting, bundling, JSON stats
  ingestion, and purity selection. Deferred until fnTech3 decides to host
  `FnQL-game` as an explicit feature.
- `5024c66`, `00991f0`: `sv_lockstep` scripting and Steam-call recording (part
  of FnQL-game differential gate G3).
- `1e8cd62`: FnQL target-withholding policy (fnTech3 has its own explicit
  profile/target availability rules).
- `ed5e1ed`, `b65fce5`, `3e36895`, `3a26655`, `b9984f7`, `5e3c1fa`: FnQL
  branding, logo/icon set, README theme, ModDB launch, and Steam promotional
  kit (`docs/GAMES.md` in fnTech3 already documents `sv_serverType`).
- `97ff4d3`, `04977f2`, `a813faa`, `3fae84b`, `f0feb16`, `83d2245`, `4eb7ba3`:
  FnQL changelog resets and merge commits.

## Validation

Observed in this tree on 2026-12-10, Windows x86 (`meson/build/win32-dev`,
MSVC 19.44.35222 x86, `/W4 /WX`, SDL3 client + dedicated server + GLx and
Vulkan/RT renderer modules):

- Full `meson compile -C meson/build/win32-dev`: 0 warnings, 0 errors across
  `fntech3.exe`, `fntech3.ded.exe`, `fnql_glx_x86.dll`, `fnql_vk_x86.dll`,
  `fntech3-launcher.exe`, `fnql-web.pak`, `fntech3-pkg.fnz`, and every native
  test target.
- Native Win32 backend compile-check (`cl /c /W4 /WX /DUSE_JOYSTICK` for
  `code/win32/{win_input,win_glimp,win_gamma,win_wndproc}.cpp`, which the
  default SDL3 `win32-dev` build skips): 0 warnings, 0 errors.
- All 170 native Meson unit tests in `meson/build/win32-dev`: 169 OK, 0 failed,
  1 skipped (`fnql_audio_loopback`, no OpenAL Soft runtime on `PATH`),
  including `fntech3_cvar_integer`, `fnql_cvar_retail_bounds`,
  `fnql_cvar_ui_policy`, `fnql_snapshot_history`, `fnql_client_cvar_compat`,
  `fnql_server_cvar_compat`, `fnql_arena_script`, `fnql_protocol_contract`,
  `fnql_netchan_profiles`, `fnql_game_identity`, `fnql_collision_capsule_trace`,
  `fnql_audio_voice_queue`, and `zlib:example` (1.3.2).
- Live headless and retail profile-config import runtime suite
  (`tests/headless_launch_tests.py` with
  `FNTECH3_HEADLESS_RUNTIME_DIR=meson/build/win32-dev` and
  `FNQL_RETAIL_QL_PATH=E:\SteamLibrary\steamapps\common\Quake Live`): 12/12 OK,
  exercising real `fntech3.exe` and `fntech3.ded.exe` against retail
  `qagamex86.dll` and `campgrounds` in isolated `.tmp/` home paths.
- Real C/C++ compiler harness tests: `tests/cvar_range_check_tests.py` (3/3 OK),
  `tests/ql_server_type_tests.py` (all 16 profiles + mutations OK), and
  `tests/stvef_server_messages_tests.py` (OK).
- 24/24 Waves 1-5 Python source and tooling suites passed, plus
  `tests/release_packaging_tests.py` (54 tests: 53 OK, 1 skipped for Windows
  symlink privilege), `tests/release_workflow_tests.py` (24/24 OK), and
  `tests/glx/glx_runtime_sweep_tests.py` (`GlxWorkflowTests`, 3/3 OK).

Not observed: live multi-client Steam-authenticated network joins, live
OpenAL voice playback with a remote speaker, live Vulkan driver-fault
recovery, Linux/X11/non-x86 builds, or live CI runner execution. Upstream
FnQL runtime evidence for those remains upstream evidence and does not close
fnTech3 compatibility gates on its own.
