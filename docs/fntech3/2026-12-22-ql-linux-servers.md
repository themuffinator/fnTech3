# Quake Live Linux dedicated servers

On 22 December 2026 we tested fnTech3 under Ubuntu 24.04 in WSL2 against
[QLDS build 1168250](2026-12-22-ql-linux-inventory.md). These results
apply to the Quake Live profile. The [test record](2026-12-22-ql-linux-servers.json)
identifies the initial local builds. The [Steam session record](2026-12-22-ql-steam.md)
covers the subsequent 0.3.5 checks. The [roadmap](roadmap/ql-linux.md)
tracks what remains.

| Host | Retail module and Steam | FnQL-game |
| --- | --- | --- |
| i686 | `qagamei386.so`, connected anonymously | Bot on Campgrounds |
| AMD64 | `qagamex64.so`, connected anonymously | Bot on Campgrounds |
| ARM64 under QEMU | Neither service is available in the depot for this CPU | Bot on Campgrounds |

## Reproduce the checks

Use the [dedicated build instructions](../../BUILD.md#linux).
The new `-Dql-linux-server=true` option requires Linux, the server target
and a matching 64-bit C and C++ compiler. Meson rejected a client build
and an i686 build with that option. Without it, shared Linux builds
remain i686. The experimental binaries reject other profiles before
activation. They have no release artifacts.

Give `QLDS`, `SERVER`, `PROVIDER` and `MODULE` absolute paths. Choose the
files for the same architecture. On AMD64 the two checks are

```sh
python3 scripts/ql_linux_steam_probe.py --arch x86_64 \
  --qlds "$QLDS" --engine "$SERVER" --provider "$PROVIDER"
python3 scripts/ql_linux_game_probe.py --arch x86_64 \
  --qlds "$QLDS" --engine "$SERVER" --module "$MODULE"
```

Use `--arch i686` for the existing dedicated build. For the ARM64 game
test use `--arch aarch64 --qemu-arm64` on a cross-build machine. The
emulator uses the Ubuntu cross sysroot. Only native hardware can qualify
ARM64 performance and networking.

The first check uses the retail module and a private provider built
against fnTech3's ABI. It starts an unlisted secure server, checks the
three actual library mappings, waits for both the logged-on state and
connected callback, verifies the map and pure mode, and shuts down.
Repeat with `--explicit-api` for the override. The second check stages
the matching server module in a fresh home, adds Sarge and verifies the
module name, map, bot and shutdown.

For manual use, set `fs_steampath` to the QLDS root. Set
`com_steamProvider` to the matching `libfnql_steam.so`. In the server
process, set `LD_LIBRARY_PATH` to the depot root on i686 or its
`linux64` directory on AMD64. This gives Steam access to the matching
`steamclient.so`. Both the detected API and an absolute override worked.
Relative, missing and wrong-CPU overrides left the provider inactive.
The provider and Valve's libraries stay out of release archives.

## Game and package boundaries

Only the Quake Live profile uses `vm_gameProvider fnql`. Place
`fnql_qagamei386.so`, `fnql_qagamex86_64.so` or `fnql_qagameaarch64.so`
in the appropriate `baseq3`. The loader checks the product, module, native
API, structured entry point, retail wire capability and QL bot layout.
The x86 builds default to the retail module. ARM64 defaults to FnQL-game.

On a pure Quake Live server, `sv_fnqlClientModules 1` advertises checksums
of trusted packages for enabled Windows and Linux client architectures.
Each architecture contributes its first visible package. The default is
off. With distinct i686 and AMD64 client packages mounted, all three hosts
published two checksums with the switch on and none with it off. This
does not prove that a native client can join a stock retail server.

The Linux i686 client now has an explicit Quake Live option for the
FnQL-game UI and cgame. Put a matching `fnql_game_client.pk3` in
`baseq3` and select `+set vm_uiProvider fnql +set vm_cgameProvider fnql`.
For a local match, add `fnql_qagamei386.so`, select `+set vm_gameProvider fnql`
and enable `+set sv_fnqlClientModules 1` on the pure host. These settings
leave the other profiles and Win32 module selection alone.

The client pins the local module bytes before connecting. On a pure
restart it checks those bytes against the first eligible package and
checks the package against `sv_fnqlClientPaks`. Its proof uses that
package's checksum. The i686 test entered a local pure Campgrounds match.
With package acceptance off, the UI was rejected before active play.
This was a local module test without a signed-in Steam user.

The [opt-in extension host](../fnql/SERVER_EXTENSIONS.md) ran the recorder
with both game providers on i686 and AMD64, and with FnQL-game under
ARM64 emulation. An operator message reached the
recorder, an intentional failure unloaded it, and a reload restored
events while the same map stayed up.

## Evidence limits

The two x86 servers returned protocol 91 to a loopback `getinfo` query.
Both engines and QLDS changed from Campgrounds to Blood Run. QLDS did
not answer the timed `getinfo` check. A2S_INFO timed out for all three
implementations with listing disabled. The [later retail checks](2026-12-22-ql-steam.md)
verified live tickets, pure play, a map change and a reconnect on both
x86 servers with both game providers. Public listing, VAC enforcement,
stats and unattended Workshop remain open.

On Linux i686 the WebUI format test identified 1,024 resources in
the installed version 4 data pack. The Quake Live profile now requests
a browser by default. FnQL's [Linux AMD64 CEF test](https://github.com/themuffinator/FnQL/blob/main/docs/fnql/WEBUI_BACKEND.md#linux-amd64-offscreen-cef)
rendered the retail menu. The fnTech3 client remains i686, so it cannot
load that AMD64 library. Its browser integration still needs a compatible
runtime and a separate test with the Quake Live profile. The minqlx
bridge awaits licensing review.
