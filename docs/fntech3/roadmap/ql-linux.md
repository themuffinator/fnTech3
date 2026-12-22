# Quake Live on Linux

The [development roadmap](../ROADMAP.md) tracks this work alongside
[FnQL's Linux plan](https://github.com/themuffinator/FnQL/blob/main/docs/fnql/QL_COMPATIBILITY_ROADMAP.md#9-native-linux-support).
Use the same IDs when comparing results. Verify each project's build targets
independently. See [dependencies](baseline.md#quake-live-on-linux)
and the [compatibility ledger](../COMPATIBILITY.md).

## QLINUX completion checkpoints

As of 22 December 2026, all ten tasks remain open. The 30% estimate includes
the [local server tests](../2026-12-22-ql-linux-servers.md) and [authenticated
retail sessions](../2026-12-22-ql-steam.md). The i686 client can opt into
FnQL-game for Quake Live. Shared targets and release policy are unchanged.

| Task / state | Evidence so far | Remaining work |
| --- | --- | --- |
| QLINUX-01 — Partial | [QLDS and desktop inventory](../2026-12-22-ql-linux-inventory.md) | Compare startup, calls, traffic and operator requirements. |
| QLINUX-02 — Partial | Anonymous login, ticket validation and release on i686 and AMD64. Signed-out clients received the missing-ticket refusal. | Verify operator accounts, VAC enforcement, listing, stats and Workshop. |
| QLINUX-03 — Partial | Win32 retail players joined both x86 hosts with both game providers, changed maps and rejoined. | Check browser discovery, unattended Workshop, A2S, ZMQ and operator workflows. |
| QLINUX-04 — Partial | Opt-in ARM64 server and FnQL-game bot under QEMU. | Test hardware, native Steam and packaging. |
| QLINUX-05 — Partial | [Native event recorder](../../fnql/SERVER_EXTENSIONS.md) with both providers. | Complete actions, scheduling, permissions and game events. |
| QLINUX-06 — On hold | No minqlx host. | Await licensing review before implementing the bridge. |
| QLINUX-07 — Partial | The i686 resource and backend tests pass. | Qualify an in-process browser for the client architecture or a separate browser process. FnQL's AMD64 CEF build cannot load in an i686 process. |
| QLINUX-08 — Decision pending | Shared builds remain x86. | Qualify AMD64 modules, Steam and play. |
| QLINUX-09 — Decision pending | ARM64 client disabled. | Assess native dependencies and hardware. |
| QLINUX-10 — Partial | The i686 client passed a local pure match with the opt-in package. Win32 fnTech3 played on both stock QLDS builds. | Test a signed-in Linux client and its actual package on an unchanged stock server. |

## QLINUX task evidence and acceptance

- [ ] **QLINUX-01 — P0, qualification. Compare QLDS with the desktop installation.**
  Use the read-only inventory on Ubuntu 24.04. Keep hashes and redacted
  schemas. Compare the server's startup files, commands, cvars, Steam calls,
  A2S queries, ZMQ stats and RCON messages with fnTech3 under `ql`. Identify
  Workshop ownership and survey actual operator plugins.
- [ ] **QLINUX-02 — P1, integration. Qualify Linux GameServer services.**
  Keep the tested absolute overrides, callback layout, secure login,
  ticket checks and shutdown. Verify operator login, VAC enforcement,
  listing, rules and stats. Confirm unrelated profiles never select
  Quake Live's Steam runtime.
- [ ] **QLINUX-03 — P1, qualification. Host retail clients.**
  Preserve the direct joins, pure play, map changes and reconnects on
  i686 and AMD64. Test browser joins and Workshop retrieval. Compare A2S
  and ZMQ against QLDS. Check staged binaries, game discovery and the
  other profiles before release.
- [ ] **QLINUX-04 — P2, qualification. Establish ARM64 hosting requirements.**
  Verify the availability of a legitimate ARM64 Steam runtime. Require native
  Ubuntu hardware, module, network and package tests before support claims.
- [ ] **QLINUX-05 — P1, implementation. Add optional server extensions.**
  Define a versioned interface for commands, events, permissions, logging
  and scheduling. Keep game state behind explicit module capabilities.
  Check disabled behavior, plugin failure and frame budgets.
- [ ] **QLINUX-06 — P2, decision. Support minqlx plugins.**
  Review licensing and runtime ownership first. Test an optional Python
  adapter with unmodified plugins, event ordering, commands, storage and
  reload. Publish the supported capabilities for each game module.
- [ ] **QLINUX-07 — P1, implementation. Run the retail WebUI.**
  Use offscreen CEF on Linux.
  Keep Windows x86 Awesomium intact. Verify the installed `web.pak`,
  `asset://ql/`, synchronous `qz_instance` calls, input and renderer restarts.
- [ ] **QLINUX-08 — P1, decision. Establish the AMD64 client path.**
  Resolve native game and UI module hosting before enabling a target.
  Test Steam identity, tickets, friends, lobbies, Workshop, menus, demos,
  graphics, audio, input and real matches independently of Windows.
- [ ] **QLINUX-09 — P3, decision. Assess the ARM64 client.**
  Keep it disabled pending a target decision. Require native client
  dependencies, a build and test suite, module hosting and hardware runs.
- [ ] **QLINUX-10 — P0, decision. Verify retail purity.**
  Investigate this alongside the server work. Keep the actual module
  package identity in the proof. Treat explicit cross-architecture package
  acceptance on cooperating servers as a separate result. Require a
  genuine Steam-authenticated match on an unchanged retail pure server
  before claiming interoperability in this direction.
