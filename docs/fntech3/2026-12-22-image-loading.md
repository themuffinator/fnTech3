# PCX and TGA image loading

## What changed

The renderer now skips PCX scanline padding, accounts for the image origin
and expands palette indices directly into the RGBA buffer. This removes the
temporary one-byte-per-pixel image. The 1024-pixel limit includes the last
pixel, consistent with QLSRP's `LoadPCX` check on the inclusive maximum.

The TGA reader checks all RLE packets before allocating the image. It still
accepts packets that cross rows. This check adds a pass over packet headers,
which costs more for streams with many short runs. Jedi Academy and Jedi
Outcast now write top-down images in the correct order on the first pass.
The other profiles keep their previous row order and warnings.

## File comparisons on Windows x86

We linked the loaders from `a4be501b` and the revised versions into one
standalone test program with Clang 20.1.7 (`--target=i686-pc-windows-msvc -O2`).
The probe read each image from the local PK3 archives into memory, selected
the corresponding profile and compared the dimensions and every RGBA byte.
These are decoder checks. No game executable ran.

| Installation | TGA files identical to baseline | Newly decoded |
| --- | ---: | ---: |
| Quake III Arena, Steam | 4,281 | 0 |
| Quake Live, Steam | 497 | 0 |
| Return to Castle Wolfenstein | 1,057 | 0 |
| Wolfenstein Enemy Territory | 1,007 | 0 |
| Star Trek Voyager Elite Force | 851 | 0 |
| Jedi Academy | 470 | 0 |
| Jedi Outcast | 494 | 0 |
| American McGee's Alice | 284 | 0 |
| Heavy Metal F.A.K.K.2 | 11 | 0 |
| Medal of Honor Allied Assault 1.00 | 2,854 | 1 |

Of 139 PCX files across the local Quake III Arena collection and Alice,
135 matched the baseline. The other four matched Pillow 11.3.0 after the
padding fix. Three 33×33 alpha maps in `map_wvwq3dm7.pk3` use 34 bytes per
row. The 17×17 `tm5_mr.pcx` in `tm5.pk3` uses 18. The old decoder displayed
padding as the first pixel of the next row.

## Medal of Honor's 16-bit sprite

`main/Pak2.pk3` contains `textures/sprites/sharpflame2.tga`, a 32×32
uncompressed type 2 image. The header declares 16 bits per pixel and one
attribute bit. The MOHAA profile now reads these pixels as A1RGB555 and
uses opaque RGB555 when the header declares zero attribute bits. Other
profiles still reject this depth. The same rules apply before upload to
either renderer. Filtering, lighting and shader blending are unchanged.

All 1,024 high bits in this file are zero. The new decoder therefore
returns zero alpha throughout. Pillow agrees on RGB but treats the file as
opaque. The retail `sharpflame2` shader in `Pak0.pk3` actually references
`sharpflame.tga` in both bundles. We have no retail rendering observation
for the 16-bit file.

## Regression checks

Run `meson test -C meson/build/win32-dev fnql_tga_pcx_loader` for in-memory
fixtures covering packet boundaries, truncation, row padding, allocation
failures and cleanup. Run `python tests/jka_tga_origin_tests.py` in a Win32
developer shell for the row order, warning and bit-depth rules across all
sixteen profiles.
