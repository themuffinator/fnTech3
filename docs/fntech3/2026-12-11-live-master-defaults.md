# Live Master Server Audit and Multi-Game Defaults, 2026-12-11

This record documents a live UDP (IPv4 and IPv6) audit of retail and community
master servers across all six fnTech3 multiplayer profiles that use legacy id
Tech 3 master lists (`q3`, `rtcw-mp`, `wolfet`, `stvef-mp`, `jka-mp`, `jk2-mp`),
removes unresponsive/retired default masters per invariant 12, fixes retail
config clobbering of `sv_master2..sv_master5`, and fixes IPv6 `getserversExt`
query names and Holomatch mixed IPv6/hex-IPv4 parsing. The machine-readable
companion is [2026-12-11-live-master-defaults.json](2026-12-11-live-master-defaults.json).

Evidence levels: Source, Unit, Build, Live. No additional gate closes; existing
passes (`Holomatch cgame / UI` and `Optional services`) remain verified.

## Observed retail config collision

All six retail executables (`quake3.exe`, `WolfMP.exe`, `et.exe`, `stvoyHM.exe`,
`jamp.exe`, `jk2mp.exe`) registered `sv_master1` with flags `0` (not archived)
and `sv_master2..sv_master5` with `CVAR_ARCHIVE` — storing empty strings in
`sv_master2..sv_master5` (and `"master.gamespy.com:27900"` in `stvoyHM.exe`'s
`sv_master2`, `0x4340a8`). Because `Com_ExecuteCfg()` runs before `SV_Init()`,
a player running fnTech3 against a retail installation inherited retail
`BaseEF/hmconfig.cfg`'s `seta sv_master2 "master.gamespy.com:27900"` (or empty
`sv_master2..sv_master5`), silently overwriting fnTech3's built-in defaults.

## Live UDP master audit (2026-12-11)

Every candidate hostname was queried directly over UDP on its profile's default
master port with `getservers <protocol> full empty` (IPv4 and IPv6) and
`getserversExt <game> <protocol> full empty` (IPv6). Hostnames sharing an IPv4
address were deduplicated (`directory.ioquake3.org` = `master.ioquake3.org` on
`138.68.50.7`; `master0.etmaster.net` = `etmaster.net` on `91.220.53.121`;
`master.jk2mv.org` = `master.ouned.de` on `78.47.50.174`, where
`master.jk2mv.org` also published an unresponsive AAAA record
`2a01:4f8:c0c:69a1::1` on 29060/28060 while `master.ouned.de` is IPv4-only).

| Profile | Port / Proto | Configured live defaults (`sv_master1..5`) | Live servers (IPv4 / IPv6 ext) | Dropped retired / unresponsive / duplicate |
| --- | --- | --- | --- | --- |
| `q3` | `27950` / `68` | `master.quake3arena.com`, `master.ioquake3.org`, `master.maverickservers.com`, `master0.excessiveplus.net`, `dpmaster.deathmask.net` | 984, 909, 428, 213, 182 (195 v6 ext `Quake3Arena`); 1,505 combined in client | `master3.idsoftware.com` (NXDOMAIN), `master.quakeservers.net` (timeout), `directory.ioquake3.org` (duplicate IP) |
| `rtcw-mp` | `27950` / `60` | `wolfmaster.idsoftware.com`, `master.iortcw.org`, `dpmaster.deathmask.net` | 87, 30 (31 v6 ext `wolfmp`), 57 (57 v6 ext `wolfmp`); 103 combined in client | `wolfmaster.s4ndmod.com` (timeout), `master.rtcwmp.com` (timeout) |
| `wolfet` | `27950` / `84` | `etmaster.idsoftware.com`, `master.etlegacy.com`, `etmaster.net` | 482, 378, 152; 557 combined in client | `master0.etmaster.net` (duplicate IP) |
| `stvef-mp` | `27953` / `24` | `efmaster.tjps.eu`, `master.stvef.org` | 26 (34 v6 ext `EliteForce`), 25 | `master.stef1.ravensoft.com:27953` (timeout), `master.gamespy.com:27900` (NXDOMAIN), `master.ioef.org` (timeout) |
| `jka-mp` | `29060` / `26` | `master.jkhub.org`, `master.ouned.de`, `master.moviebattles.org` | 247, 223, 72; 261 combined in client | `masterjk3.ravensoft.com` (timeout), `master.openjk.org` (NXDOMAIN), `master.jk2mv.org` (duplicate IPv4 + dead IPv6) |
| `jk2-mp` | `28060` / `15` (16) | `master.jkhub.org`, `master.ouned.de` | 32 (41 p16), 25 (36 p16); 33 combined (p15) in client | `masterjk2.ravensoft.com` (timeout), `master.jk2files.com` (timeout), `master.jk2mv.org` (duplicate IPv4 + dead IPv6) |

Profiles with no legacy UDP master defaults remain empty: `quakelive` (Steam),
`mohaa` (retired GameSpy), `q3-ihv`, `q3test`, `alice`, `fakk2`, and all
single-player profiles.

## Engine changes

- **`code/qcommon/game_profile.h` & `code/qcommon/game_profile.cpp`:**
  - Added `Com_GameMasterServer( int index )` returning each profile's
    confirmed-live default masters (`Com_GameDefaultMasterServer()` and
    `Com_GameCommunityMasterServer()` delegate to indices `0` and `1`).
  - Added `Com_GameMasterServerIsRetired( const char *address )` recognizing
    confirmed-dead legacy master hostnames (case-insensitive, ignoring optional
    `:port`).
  - Added `Com_GameMasterQueryName()` returning the profile's IPv6
    `getserversExt` game token (`Quake3Arena`, `wolfmp`, `EnemyTerritory`,
    `EliteForce`, `JediAcademy`, `JediOutcast`).
- **`code/server/sv_init.cpp`:**
  - Populated `sv_master1..sv_master5` from `Com_GameMasterServer( index )`
    (`CVAR_ARCHIVE_ND`).
  - Upgraded empty (`""`) or confirmed-retired values inherited from retail
    configs to the slot's live default, then replayed
    `Com_StartupVariable( sv_master[index]->name )` so explicit command-line
    `+set sv_masterN ...` overrides (including `+set sv_masterN ""`) always win.
- **`code/client/client_stvef_masters.hpp` & `code/client/cl_main.cpp`:**
  - `CL_GlobalServers_f` now uses `Com_GameMasterQueryName()` for IPv6
    `getserversExt` (fixing `wolfmp` for `rtcw-mp` and `EliteForce` for
    `stvef-mp`, where `Quake3Arena` and `STEF1` returned 0 servers).
  - Extracted `CL_STVEFParseMasterEntry` with optional `/` terminator support
    and used it inside `CL_ServersResponsePacket` so Holomatch IPv6
    `getserversExtResponse` packets mixing binary `/<16B IPv6><2B port>`
    entries with 12-char Holomatch ASCII hex `\<12 hex>` IPv4 entries parse in
    full (34 servers parsed live from `efmaster.tjps.eu` over IPv6).

## Verification

- **Build:** Win32 x86 MSVC `meson/build/win32-dev/fntech3.exe` (SHA-256
  `af1e5a168de502b833a4a2cce4e560c3da1396d00b1115b7b385e76aa845baba`) and
  `meson/build/win32-dev/fntech3.ded.exe` compiled and linked with zero
  warnings/errors.
- **Unit tests:** `tests/legacy_server_discovery_tests.py` (9/9 OK),
  `tests/stvef_master_list_tests.py` (5/5 OK),
  `tests/server_cvar_compat_source_tests.py` (8/8 OK),
  `tests/generate_docs_tests.py`, `tests/player_manual_tests.py`.
- **Live client verification (`fntech3.exe`, windowed, isolated homes inheriting
  real retail basepath configs):**
  - `stvef-mp` (inheriting retail `BaseEF/hmconfig.cfg` with
    `master.gamespy.com:27900`): migrated cleanly to `sv_master1 =
    efmaster.tjps.eu` (26 servers) and `sv_master2 = master.stvef.org` (25
    servers); IPv6 `net_enabled 7` parsed 34 mixed servers from
    `efmaster.tjps.eu` (`[2a01:4f8:231:1717::1]:27953`); CLI `+set sv_master2
    ""` override preserved.
  - `q3`: all 5 masters queried, 1,505 unique live servers parsed.
  - `rtcw-mp`: all 3 masters queried (103 unique live servers); IPv6
    `net_enabled 7` parsed 31 servers from `master.iortcw.org` and 57 from
    `dpmaster.deathmask.net` via `getserversExt wolfmp`.
  - `wolfet`: all 3 masters queried, 557 unique live servers parsed.
  - `jka-mp`: all 3 masters queried, 261 unique live servers parsed.
  - `jk2-mp`: both masters queried, 33 unique live servers parsed (protocol 15).
