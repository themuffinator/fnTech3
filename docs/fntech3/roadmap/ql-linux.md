# Quake Live on Linux

The [development roadmap](../ROADMAP.md) tracks this work alongside
[FnQL's Linux plan](https://github.com/themuffinator/FnQL/blob/main/docs/fnql/QL_COMPATIBILITY_ROADMAP.md#9-native-linux-support).
Use the same IDs when comparing results. Verify each project's build targets
independently. See [dependencies](baseline.md#quake-live-on-linux)
and the [compatibility ledger](../COMPATIBILITY.md).

## QLINUX completion checkpoints

As of 22 December 2026, all ten tasks remain open. The estimated 5% covers
the first comparison of the files shipped by Steam. Shared build targets,
client providers and release policy are unchanged.

| Task / state | Evidence so far | Remaining work |
| --- | --- | --- |
| QLINUX-01 — Partial | [QLDS and desktop inventory](../2026-12-22-ql-linux-inventory.md) | Compare startup, calls, traffic and operator requirements. |
| QLINUX-02 — Not started | Linux provider loader exists. | Qualify the actual runtime on each eligible architecture. |
| QLINUX-03 — Not started | The baseline supports protocol 91. | Validate retail clients on Linux hosts. |
| QLINUX-04 — Decision pending | No retail ARM64 module in the observed package. | Decide target and game provider, then test on hardware. |
| QLINUX-05 — Not started | Existing RCON and stats integrations remain available. | Design and test a native extension interface. |
| QLINUX-06 — Decision pending | No minqlx host. | Review plugin needs and Python distribution. |
| QLINUX-07 — Decision pending | Retail Awesomium is Windows x86. | Determine how to host the retail document on Linux. |
| QLINUX-08 — Decision pending | Shared builds remain x86. | Qualify AMD64 modules, Steam and play. |
| QLINUX-09 — Decision pending | ARM64 client disabled. | Assess native dependencies and hardware. |
| QLINUX-10 — Decision pending | The retail purity proof names `cgamex86.dll`. | Establish what a stock server will accept. |

## QLINUX task evidence and acceptance

- [ ] **QLINUX-01 — P0, qualification. Compare QLDS with the desktop installation.**
  Use the read-only inventory on Ubuntu 24.04. Keep hashes and redacted
  schemas. Compare the server's startup files, commands, cvars, Steam calls,
  A2S queries, ZMQ stats and RCON messages with fnTech3 under `ql`. Identify
  Workshop ownership and survey actual operator plugins.
- [ ] **QLINUX-02 — P1, integration. Qualify Linux GameServer services.**
  Preserve absolute overrides and reject mismatched binaries. Verify
  callback layout, login, ticket acceptance and refusal, Steam listing,
  rules, stats and shutdown with the matching private provider. Exercise
  missing services. Confirm unrelated profiles never select QL's runtime.
- [ ] **QLINUX-03 — P1, qualification. Host retail clients.**
  Prove direct and browser joins, pure play, Workshop retrieval, map changes
  and reconnects with stock clients. Compare A2S and ZMQ against QLDS.
  Repeat on AMD64 only after target approval. Check staged binaries, game
  discovery and the other profiles before release.
- [ ] **QLINUX-04 — P2, decision. Establish ARM64 hosting requirements.**
  Review [deferred FnQL-game hosting](../2026-12-10-fnql-upstream-sync.md#not-ported)
  and the availability of a legitimate ARM64 Steam runtime. Require native
  Ubuntu hardware, module, network and package tests before support claims.
- [ ] **QLINUX-05 — P1, implementation. Add optional server extensions.**
  Define a versioned interface for commands, events, permissions, logging
  and scheduling. Keep game state behind explicit module capabilities.
  Check disabled behavior, plugin failure and frame budgets.
- [ ] **QLINUX-06 — P2, decision. Support minqlx plugins.**
  Review licensing and runtime ownership first. Test an optional Python
  adapter with unmodified plugins, event ordering, commands, storage and
  reload. Publish the supported capabilities for each game module.
- [ ] **QLINUX-07 — P1, decision. Run the retail WebUI.**
  Evaluate Linux runtime options, including offscreen CEF if approved.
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
