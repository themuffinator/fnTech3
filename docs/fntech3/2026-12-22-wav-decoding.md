# WAV decoding and Medal of Honor sound lengths

All 9,696 WAVs in the eleven collections below decoded identically through
the whole-file and stream paths on Windows x86. The [fixture results](2026-12-22-wav-decoding.json)
give the compiler, build identity, archive selection, byte counts and hashes.

## Where Medal of Honor sounds end

Six sounds in Medal of Honor 1.00 use IMA ADPCM. In each file, the RIFF
`fact` chunk gives a frame count shorter than the capacity of the compressed
blocks. The previous decoder played that entire capacity. For example,
`Amb_M3_FirstHits_01.wav` holds 40 blocks of 2,041 frames but declares 79,872
frames at 44.1 kHz. The 1,768 extra frames added about 40 ms to that sound.

The codec now uses the declared length if it ends inside the last block.
Absent or implausible counts leave the original block calculation in place.
Each of the six decoded sounds matched the corresponding prefix from the same
file with its `fact` tag hidden. The file data establishes where each recording
ends. The retail executable's playback behavior was not measured.

The decoder reads complete blocks in batches of up to 12 KiB, or one larger
block if required. It still retains the decoded PCM for ADPCM streams. Only
the Medal of Honor profile accepts this encoding.

## Shared PCM conversion

Whole sounds previously needed both a full source buffer and a full decoded
buffer for conversion. Registered sounds now need one allocation for the
result and 12 KiB of scratch space on the stack. Streams use the same loop.
The codec accepts signed PCM32 in four-byte containers and keeps the high
16 bits, including for left-aligned samples in extensible files. It retains
any partial source sample across a stalled read and accepts unaligned output.

Both mixers still receive their usual PCM formats. The change leaves OpenAL
spatialization, occlusion, EFX, zones, HRTF and the legacy mixer untouched.
It adds no alternate playback mode.

## Verification

The probe linked the production WAV codec to memory-backed filesystem and
allocator adapters. It read the installed archives without extracting assets,
selected the last matching path in archive name order and also read loose
IHV Test files. Duplicate paths counted once per collection. Each stream
request used an 8,192-byte unaligned buffer with filesystem reads limited to
457 bytes. All 9,690 PCM files matched Python's `wave` reader. The six IMA
files passed the prefix check above. FnQL independently matched all 538
Quake Live files.

| Collection | WAVs |
| --- | ---: |
| Quake III Arena, pak0 to pak8 | 614 |
| Quake III IHV Test | 90 |
| Quake Live | 538 |
| Return to Castle Wolfenstein | 1,503 |
| Wolfenstein Enemy Territory | 1,084 |
| Elite Force | 481 |
| Jedi Academy | 302 |
| Jedi Outcast | 309 |
| Alice | 1,896 |
| F.A.K.K.2 | 1,674 |
| Medal of Honor | 1,205 |

Run `python -m pytest tests/wav_header_bounds_tests.py tests/wav_payload_tests.py`
for the synthetic cases. They cover header errors, odd chunks, truncation,
interrupted reads, conversion, the scratch-space limit and independent IMA
sample values. The installed-data check covers the codec only. Search order,
listening tests, Q3Test and separate SP/MP runtime behavior remain outside
that check.
