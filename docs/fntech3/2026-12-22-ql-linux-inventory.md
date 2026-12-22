# Quake Live Linux server inputs

## Scope

This is the first [QLINUX-01](roadmap/ql-linux.md) comparison for `ql`.
It covers static inspection, synthetic unit tests and files from legitimate
installations. No engine or game executable ran. The [inventory](2026-12-22-ql-linux-inventory.json)
contains only file identities, header fields and comparison results.

We compared the fnTech3 source at `a4be501b` with SteamCMD app 349090
build 1168250 and the desktop game, app 282440. The [inventory script](../../scripts/ql_linux_inventory.py)
and tests match [FnQL commit `a88af21`](https://github.com/themuffinator/FnQL/commit/a88af21346fd5b2d8ab16c2ea70d33ba8d67c2c4).
We ran them with Python 3.12.3 on Ubuntu 24.04.3 AMD64 under WSL 2.
The script runs independently of profile selection and discovery.

```sh
python3 scripts/ql_linux_inventory.py --qlds "$QLDS_ROOT" --retail "$QL_ROOT"
python3 -m unittest discover -s tests -p ql_linux_inventory_tests.py
```

Supply either root on its own to check just that installation. Exit 1
identifies an incomplete or invalid layout. Exit 0 means the expected files
passed the header and archive checks. Look at `same_module_bytes` for the
separate comparison between installations. The tool bounds each input at
8 MiB, uses fixed paths and never extracts modules or loads code.

## Observations

The fnTech3 and FnQL reports matched on the same inputs. All eight unit tests
passed on Ubuntu, including wrong architectures, ambiguous archive entries,
bad CRCs, oversized data and a link outside the installation.

| QLDS server | Steam API | Server module |
| --- | --- | --- |
| `qzeroded.x86` (i686) | `libsteam_api.so` | `qagamei386.so` |
| `qzeroded.x64` (AMD64) | `linux64/libsteam_api.so` | `qagamex64.so` |

Both installations contain the same `baseq3/bin.pk3`. Its only client game
and UI libraries are Windows x86 DLLs. Neither installation provides an
ARM64 game module in that archive. Static inspection with `readelf -dW` and
`nm -D` found 11 Steam imports in each server. The matching Steam API library
exports all 11. These checks leave call conventions, startup and ticket
handling open.

## Implications for fnTech3

* [Steam lookup](../../code/platform/fnql_steam.cpp) uses the Quake Live
  installation root and a single Linux filename. An AMD64 host would need
  to select the right subdirectory while keeping explicit overrides intact.
  Both engines expect `libfnql_steam.so`. The private provider built
  `fnql_steam.so` on AMD64 with FnQL's headers. Verify the filename and
  ABI separately with fnTech3. The i686 provider build still fails eight
  ABI checks against FnQL.
* [Profile module selection](../../code/qcommon/game_profile.cpp) supports
  the Linux `qagame` x64 alias. The QL pure proof still names
  `cgamex86.dll`. A server filename cannot establish a Linux client path.
* [Shared builds](../../BUILD.md) remain x86. Decide whether to host
  FnQL-game before attempting ARM64 or native client work. Keep the
  existing profile boundaries and record actual sessions in the
  [ledger](COMPATIBILITY.md) before promoting any gate.
