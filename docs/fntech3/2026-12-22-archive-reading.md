# Archive reads and file listings on Windows x86

## What changed

Opening a second entry in the same PK3 could disturb a stream already in
use. Nested reads now get their own file and decoder. Looking up metadata,
reading a comment or inspecting extra fields preserves the stream position.
The previous reader could return the first 137 bytes of a large file, then
fail on a later refill after a metadata query.

The reader checks the central directory and each local record before
reading its data. It can seek straight to a byte in an uncompressed entry.
Deflated entries still need decompression up to the requested position.
Whole-file reads check the length and CRC before handing off the buffer.

## Installed archives

We built an x86 probe with Clang for each engine’s ZIP reader. fnTech3 used
zlib 1.3.2 and FnQL used its built-in inflater. Both opened every entry
below. The order, flags, compression method, sizes, declared CRC and
filename length and checksum matched Python’s ZIP reader for all 91,771
entries. The table counts operations per engine.

| Game | Archive | Entries | Reads | Stored seeks | Bytes checked |
| --- | --- | ---: | ---: | ---: | ---: |
| Quake Live | pak00.pk3 | 9,285 | 11 | 6 | 82,135,518 |
| Quake Live | bin.pk3 | 5 | 5 | 0 | 3,473,404 |
| Quake III Arena | pak0.pk3 | 3,539 | 9 | 10 | 91,870,029 |
| Jedi Academy | assets0.pk3 | 15,346 | 7 | 7 | 74,960,451 |
| Jedi Academy | assets2.pk3 | 62 | 9 | 6 | 3,975,388 |
| Jedi Outcast | assets0.pk3 | 6,674 | 9 | 7 | 80,560,286 |
| Alice | pak0.pk3 | 7,723 | 9 | 10 | 40,700,529 |
| Elite Force | pak0.pk3 | 19,069 | 9 | 10 | 83,513,826 |
| Medal of Honor | Pak0.pk3 | 11,175 | 9 | 7 | 39,216,924 |
| Return to Castle Wolfenstein | pak0.pk3 | 4,775 | 9 | 10 | 67,177,001 |
| Return to Castle Wolfenstein | mp_pak0.pk3 | 783 | 9 | 6 | 60,000,910 |
| Enemy Territory | pak0.pk3 | 3,725 | 9 | 7 | 63,647,448 |
| F.A.K.K.2 | pak0.pk3 | 9,610 | 7 | 10 | 42,089,152 |
| **Total** | | **91,771** | **111** | **96** | **733,320,866** |

The probes alternated between two open entries and compared CRCs of
the returned ranges with the CRCs of the same bytes decoded by Python. Of the 111 reads,
78 covered entire entries. The rest checked prefixes. Stored seeks
included end of file, backwards movement and positions around 64 KiB.
The Quake Live probe also repeated the metadata query during a read of
an entry in `pak00.pk3`. Both readers finished the stream.

## Listing cost

The list keeps the first spelling and search order of case-insensitive
duplicates. Short lists still use a linear search. From 32 names onward,
a temporary hash table indexes the names already copied.

With 20,479 distinct names and case variants, the Windows x86 test counted
120,727 string comparisons, including table growth. The previous loop
would make 419,368,960 comparisons for the same input, calculated from the
position of each match and the number of names on each miss. This measures
the cost of checking for duplicates. We did not measure frame rate.

## Dedicated server check

Both Windows x86 servers used isolated homes, loopback networking and the
same Steam installation of Quake Live. They loaded the retail game module
and Steam API, listed the same 148 unique shader filenames with
`dir scripts .shader` and found `maps/campgrounds.bsp` in `pak00.pk3`.
FnQL selected the retail module after its optional FnQL-game module was
unavailable. The fnTech3 build directory had no provider DLL, so the
repeat runs pointed `com_steamProvider` at the local FnQL-Steam 0.3.2
library. No files were copied into the game installation. The servers quit
before starting a match. Sign-in, client rendering and network play remain
untested here.

The executables were built in the working trees while separate Steam
changes were in progress. Their SHA-256 digests identify the tested builds.

| Executable | SHA-256 |
| --- | --- |
| fnTech3 win32-dev | D4F34EA24E74057791527CBE8E9A3052FB095EBB32C4615F1CA99D343826A8B5 |
| FnQL win32 | C8FB2ABAAE133B94995F602A01B51512A9BDDB0E2CE594D25FE314BBD4C570F9 |

Run `meson test -C meson/build/win32-dev fntech3_unzip fnql_filesystem_listing` for the synthetic archive
and listing checks. They include allocation failures, overlapping reads,
a maximum-length comment with an embedded ZIP signature, malformed sizes
and the listing limit.
