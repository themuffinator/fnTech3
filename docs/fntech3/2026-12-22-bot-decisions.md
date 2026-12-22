# Quake Live bot decisions on Windows x86

## What the module does

On 22 December 2026, two headless FnQL runs traced the installed API 10
qagame with 14 bots on Campgrounds and nine map restarts. In each run,
the aim routine made 32 weapon 0 lookups before the bot's first scored
choice for that weapon state. Every lookup was immediately followed by
selection of the machinegun (2). No scored choice returned zero.

The second trace recorded `-1` in the caller's weapon number at all 32
lookups. The module checks that sentinel at `qagamex86.dll` offsets
`0x1a01d` through `0x1a05e`. The Quake Live profile leaves the output
untouched and reports the lookup only in developer mode. A chooser with
no positive weights can still return zero.

## What changes in fnTech3

The Windows Quake Live executable supplies the following evidence.

- At `0x4a7221` and `0x4a7353`, integer division gives the upper case's
  weight between thresholds. Quake III keeps its floating-point blend.
- At `0x49e870` and `0x49eda0`, health, full ammo, flag possession, training
  and the time until respawn affect pickup choice. A long-term goal can
  allow one second of waiting. A nearby detour allows none.
- At `0x49e650`, retail copies 64 bytes per goal. The final two words
  convey priority and next think time. Only the native retail Quake Live
  module gets those words. The FnQL-game provider and QVMs use 56 bytes.
- At `0x4a5468`, the launch filter applies to the jump pad. Travel after
  landing uses the ordinary route flags. Quake Live also rechecks a
  cached move when hazards or routing permissions change.

Shared fixes cover input bounds, allocation alignment, chat and weight
ownership across reloads, and routes entering portals outside their cluster.
RTCW retains its own movement rules and Elite Force its own item selector.

## Checks and limits

The fnTech3 dedicated server used the Quake Live profile and the installed
Steam provider. Sarge and Visor appeared in the status output on Campgrounds
and Black Cathedral. A separate run with 14 bots completed nine map
restarts. Neither run logged a weapon-number error. Black Cathedral reported
a missing intermission point. The restart run also logged a numeric cvar
warning for `sv_cylinderScale`.

The two Meson tests `fntech3_botlib_ql` and `fntech3_botlib_q3` link the
engine library and run each profile in its own process. They exercise the
weight boundaries, item and goal records, resource reloads and action
bounds. The Quake Live test also changes hazards and routing access during
a move. The [run record](2026-12-22-bot-decisions.json) distinguishes the
FnQL import trace from the fnTech3 server checks. These runs cover the
server side only. They do not establish live client interoperability or
relative bot strength.
