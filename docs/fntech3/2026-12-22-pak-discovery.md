# Jedi Academy and Jedi Outcast installation detection

The Windows x86 probe at `a4be501b` found both Jedi Academy modes in a
legitimate 1.01 installation but also reported an unknown pak (`0x604`).
The engine reported a bad installation before it could ask the player to
choose a mode. The check used by `gameMode` also failed. The same folder now
reports `0x600` and passes the installation check for both modes. Outcast
1.02a still reports both of its modes (`0x1800`).

## Why the names collide

Both games ship `base/assets0.pk3`. Outcast keeps its two configurations
there. Academy keeps them in `assets2.pk3` and uses `assets0.pk3` for maps.
The following measurements come from Academy's ZIP directory.

| Map | Uncompressed bytes | Declared CRC32 |
| --- | ---: | --- |
| `maps/academy1.bsp` | 1,770,292 | `a156c187` |
| `maps/kor1.bsp` | 12,565,400 | `10c84f35` |

The probe accepts this map pair only alongside Academy's known configuration
pak. A map pack alone, a duplicate or missing map, or conflicting configuration
metadata still fails. When each game's pak holds its own configuration pair
in the same folder, the probe reports an ambiguous installation.

## Checks and timing

The probe now groups directory lookups and reads each candidate archive once
for all applicable modes. The shared ZIP reader follows the filesystem's case
and separator rules. Q3Test also checks compression, encryption, disk numbers
and local record bounds. Synthetic fixtures cover all six Q3Test releases.

On Windows x86, 11 read-only installations covered 15 profiles. Only Academy's
markers changed. The median time to check all 11 fell from **98.04 ms to
33.46 ms**. These figures measure warm installation probes only. Builds ran
concurrently, so individual timings varied.

The comparison linked the same small Clang 20.1.7 driver to the original and
revised `game_profile.cpp`. For each root the driver called
`Com_ProbeGameProfileMarkers` once to warm up, timed 50 calls with
`std::chrono::steady_clock`, and checked that the result stayed constant.
The two builds alternated order across five rounds. Each round summed the
per-root mean times. No game executable or retail module ran.

The [measurements and test commands](2026-12-22-pak-discovery.json) cover
directory metadata and unit tests. Gameplay, mode relaunch and network
compatibility need separate runtime checks.
