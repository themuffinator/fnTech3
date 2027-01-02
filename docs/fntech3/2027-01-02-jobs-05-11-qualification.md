# JOB-05 through JOB-11 implementation, tuning and Windows x86 qualification

This record documents the integrated implementation, multi-compiler verification,
quiet-host `JOB-10` worker/grain/memory tuning sweeps, `JOB-11` paired live
qualification trials, pixel-exact engine screenshot parity, rollback drills and
rollout decisions closing `JOB-05` through `JOB-11` on Windows x86 (completing
all eleven tasks of the `JOB` track). Machine-readable raw sweeps, distributions,
paired 95% Student-t confidence intervals, binary digests and parity hashes live
in the companion
[2027-01-02-jobs-05-11-qualification.json](2027-01-02-jobs-05-11-qualification.json).
The foundational `JOB-01` through `JOB-04` measurements remain in
[2027-01-02-jobs-01-04-evidence.md](2027-01-02-jobs-01-04-evidence.md).

## Executive summary and rollout decisions

- **Shipping defaults retained at `0`:** `com_jobWorkers 0`, `r_jobResample 0`,
  `r_jobSortDrawSurfs 0`, `s_jobAudioTraces 0`, `sv_jobVisibility 0`,
  `cl_jobCapture 0`, `cl_jobCaptureRowParallel 0`, and `com_profile 0` remain
  the shipping defaults. Every producer ships opt-in with instant global and
  per-producer rollback verified.
- **Zero default-path regression across the full Wave 1 + Wave 2 stack:** Comparing
  pre-change baseline (`6fe12921`) against the integrated `JOB-01`..`JOB-09`
  candidate (`8acbcb26`) at `com_jobWorkers 0` with all producers off shows zero
  reproducible regression across client timedemos (`four.dm_68` GLx `-0.019 ms`,
  CI `[-0.106, +0.068]`; Vulkan 3-way `A vs jobs14 vs B` recheck `+0.067 ms`,
  CI `[-0.037, +0.170]`, `B vs jobs14` `+0.025 ms`, CI `[-0.073, +0.124]`),
  Q3 6-bot listen servers (uncapped `-0.152 ms`, 125 fps `-0.488 ms`, both CIs
  span zero), WolfET `goldrush` (`glx` `+0.172 ms`, CI `[-1.679, +2.024]`;
  Vulkan 5-pair 3-way recheck `+0.027 ms`, CI `[-0.559, +0.612]`), and idle or
  bot-loaded dedicated servers (all CIs span zero; `+0.07` to `+0.17 MiB` RSS
  delta, zero worker threads allocated).
- **Strong, workload-specific parallel wins where work clears the wake floor:**
  - **Executor (`JOB-02` quiet host):** `7.10 us` 4-worker 1-chunk wake floor;
    `4.27x` (`work_16k`) to `5.95x` @ 4w / `8.30x` @ 8w (`work_64k`).
  - **Read-only collision (`JOB-06`):** Bit-for-bit trace parity across 8 profile
    rule sets and retail BSPs (`q3dm7.bsp` `11.2 KiB/worker`, `q3dm17.bsp`
    `1.98 KiB/worker`) with zero serial counter or `cm.checkcount` mutation;
    `3.95x` @ 4w / `5.82x` @ 8w / `7.89x` @ 16w on 4,096 rays over `q3dm7.bsp`
    (crossover `32–64` rays).
  - **Spatial audio (`JOB-07`):** OpenAL Soft `1.25.2` loopback 64-voice PCM
    parity (`69,120` samples, `maxAbsDiff = 0`, `bitDiffs = 0`, `underruns = 0`,
    EFX + HRTF enabled); `2.28x` p50 / `1.77x` p95 at 4w (`2.89x` / `2.18x` at
    8w) on `128` voices / `600` rays over `q3dm7.bsp`; serial remains faster
    below `s_jobAudioMinRays 64`.
  - **Server visibility (`JOB-08`):** Byte-identical multiplayer snapshots across
    all 7 shared-walk MP profiles while keeping all 6 SP profiles plus `mohaa`,
    `q3test` and `q3-ihv` strictly serial. On live dedicated servers (`com_jobWorkers 4`,
    `sv_jobVisibility 1`), `server.send_client_messages` p95 drops by **`-38.7%`**
    on Q3 12-bot (`-610.2 us`, CI `[-1025.2, -195.1]`), **`-42.9%`** on Q3
    16-bot (`-761.9 us`, CI `[-1069.2, -454.6]`), and **`-18.5%`** on QL 8-bot
    40 Hz (`-236.9 us`, CI `[-295.1, -178.8]`, native retail `qagamex86.dll`
    active), with `server.snapshot.visibility` cut by `72.2%–93.6%` (all 95% CIs
    exclude zero). Total `server.frame` p95 stays within noise because serial
    `bot_frame` + `game_run_frame` consume `75–85%` of tick CPU.
  - **Capture encoding (`JOB-09`):** `3.70x–6.84x` parallel row conversion
    (720p/1080p) and **`-93.1%`** owner-thread stall p50 on 1080p MJPEG
    (`11.44 ms -> 0.79 ms`, burst throughput `84.2 -> 211.4 FPS` at 4w) inside a
    bounded `32 MiB` / `4`-pending ring with drain-then-sync fallback and zero
    dropped frames.
  - **Draw sorting (`JOB-05`):** Eliminates `1.5 MiB/DLL` of static scratch in
    both GLx and Vulkan and scales to `2.06x` at `131,072` Q3 drawsurfs (4w),
    but real maps emit `400–2,200` drawsurfs/view where fused serial takes
    `10–30 us` vs the 4w multi-barrier floor; both draw sorting (`r_jobSortMinSurfs 32768`)
    and view gathering (`<100 us` bounds cull) deliberately stay serial on normal
    maps.
- **Pixel-exact live parity & clean rollback drills:** Across Q3 `four.dm_68`
  (`vk`, `glx`) and QL `mcsarges` (`vk`, `glx`), **12 of 12** cross-process
  `screenshotPNG` comparisons (`parallel_4w_forced` with all `Min*=1`,
  `rollback1_global_0w`, and `rollback2_optout_4w` vs `serial_0w`) produced
  **`0 / 921,600` differing pixels** and **byte-identical PNG SHA-256 digests**.
  Forced startup failure injection and 100-cycle lifecycle stress passed in
  `3.25 s` with zero leaked pins, groups, or bytes.
- **Why defaults stay `0`:** Applying the promotion rules in
  [roadmap/jobs.md](roadmap/jobs.md#benchmark-and-rollout-rules), Linux CI /
  TSan / ASan / UBSan sanitizer runs, low-core (`2–4` logical CPU) hosts, and
  multi-profile live exercises remain untested outside Windows x86, and live
  end-to-end client `four.dm_68` / listen frame times and full dedicated
  `server.frame` tails do not yet clear the `5%` end-to-end promotion gate on
  typical player counts. Shipping defaults therefore stay `0` while operators
  and power users can opt in safely per workload.
- **Compatibility ledger boundary:** This evidence closes roadmap tasks `JOB-05`
  through `JOB-11` on Windows x86 only; it does not advance any profile gate in
  [COMPATIBILITY.md](COMPATIBILITY.md).

## Build identity, commits, binary digests and automated verification

All comparison snapshots were built in place on the stable Win32 preset path
(`meson/build/win32-dev/`) using the identical command and toolchain (`MSVC
19.44.35222` x86, Meson `1.10.2`, `debugoptimized`, `vscrt=static_from_buildtype`,
`-Dstrict-warnings=true`, Vulkan SDK `1.4.313.1`, Python `3.11`) on the same
Windows 11 host (Intel Core i7-13700H 14C/20T, RTX 4060 Laptop driver
`32.0.15.9174`, `39.7 GiB` RAM, quiet host with zero competing build workers):

```powershell
.\.vscode\build-release.ps1 -Configuration RelWithDebInfo -BuildDir meson\build\win32-dev -Target both -Renderer all -Archive
```

- **Pre-change baseline:** `6fe129212c729b1b9a5d38c35651db12347e7319` (staged at `.tmp/runtime/baseline/`).
- **Wave 1 (`JOB-01`..`JOB-04`) base:** `0096572ad3e1b106bfc488f95d91318dafa44f91` (staged at `.tmp/runtime/jobs14-base/`, plus test/doc commits `e80c4b0a` and `65cae1b8`).
- **Wave 2 (`JOB-05`..`JOB-09`) integrated stack (`65cae1b8..3c92fbb8`):**
  1. `d7a3c5fb` — Add view-scoped parallel stable draw-surface radix sort for GLx and Vulkan (`JOB-05`)
  2. `2df79700` — Isolate read-only world collision queries and parallel batch tracing (`JOB-06`, including pin-leak fix on `Jobs_QuiesceForError`)
  3. `24ba7f07` — Batch spatial audio world occlusion and environment queries (`JOB-07`)
  4. `7fa7c585` — Evaluate frozen-tick per-client server visibility batches (`JOB-08`)
  5. `8acbcb26` — Add parallel row conversion and bounded async capture encoding (`JOB-09`; removes duplicate `#include "../qcommon/jobs.h"` in `cl_main.cpp`)
  6. `3c92fbb8` — Test-only stub/regex updates for 4 existing Python suites (`bsp_profile_loader`, `rtcw_one_shot`, `rtcw_loop_audio`, `webui_wiring`; zero production C/C++ diffs vs `8acbcb26`).

| Artifact | Baseline (`6fe12921`) | Wave 1 (`0096572a`) | Integrated Candidate (`8acbcb26`) |
| --- | --- | --- | --- |
| `fntech3.exe` | 15,817,728 B · `1b6fb8952911...` | 16,030,720 B · `49f02fd92e8b...` | 16,296,960 B · `6eb6c98e82ca...` |
| `fntech3.ded.exe` | 6,029,312 B · `cc06693363bc...` | 6,237,184 B · `ec42e8eae863...` | 6,443,520 B · `eeee886ecea4...` |
| `fnql_glx_x86.dll` | 2,781,184 B · `c049da243902...` | 2,795,520 B · `e1e0f3845d36...` | 2,807,296 B · `bb1df644a71e...` |
| `fnql_vk_x86.dll` | 4,228,096 B · `b607c8ad08b8...` | 4,246,528 B · `cf8b68ebedbd...` | 4,257,792 B · `542674030cc9...` |
| `fntech3-pkg.fnz` | 6,516,445 B · `4646c0d58834...` | 6,516,445 B · `4646c0d58834...` | 6,516,445 B · `4646c0d58834...` |
| `fnql-web.pak` | 59,101 B · `63e15b6f2701...` | 59,101 B · `63e15b6f2701...` | 59,101 B · `63e15b6f2701...` |

Full 64-character SHA-256 digests are recorded in the JSON companion.

### Integrated build, multi-compiler, loopback and live-smoke checks

- **Full Meson Win32 build:** `330 / 330` targets built cleanly under `-Dstrict-warnings=true`.
- **Static renderer client links (`-Drenderer-dlopen=false`):** `glx` **PASS** (`18,482,176 B`); `vk` (`-Dvulkan-rt=true`) **PASS** (`19,931,136 B`); `vk` (`-Dvulkan-rt=false`) remains blocked by pre-existing unrelated `code/renderervk/vk.c:9173` (`709fc6b7`).
- **Multi-compiler 0-warning checks (verified independently per producer):** MSVC x86 `/O2 /W4 /WX` (both `/permissive-` and plain), Clang `-m32 -O2 -Wall -Wextra -Werror`, and MinGW32 GCC `-m32 -O2 -Wall -Wextra -Werror`, plus build parity across `meson.build`, `CMakeLists.txt` and `Makefile`.
- **Integrated Meson & OpenAL Soft loopback suites:** `18 / 18` non-loopback JOB/audio/collision/PNG suites PASS; with OpenAL Soft `1.1 ALSOFT 1.25.2` (`soft_oal.dll`), both `fnql_audio_loopback_tests` and `fntech3_audio_world_batch_tests --require-loopback` **PASS** (`64` voices = 32 one-shots + 32 loops + continuous stream + pause/mute + device recovery + map restart; `69,120` float32 samples, `RMS = 0.027425`, `maxAbsDiff = 0`, `bitDiffs = 0`, `underruns = 0`, `EFX = yes`, `HRTF = yes`).
- **Python regression audit:** `261 / 267` Python suites touching `JOB-05`..`JOB-09` code PASS (zero new regressions; `renderer_api_version_tests.py` `3/3` PASS against live `8acbcb26` DLLs; `roadmap_index_contract_tests.py` and `generate_docs_tests.py` PASS; the 6 remaining failures are pre-existing on `main`).
- **Combined all-producers-on live smoke (`com_jobWorkers 4`, all 6 producer cvars `1` with `Min*=1`, `com_profile 2` / `65536` spans):** `5 / 5` PASS (`q3_vk` `6,775` spans, `q3_glx` `6,183` spans, `ql_vk` `11,055` spans, `q3_ded` `1,192` spans, `ql_ded` `1,196` spans; `0` dropped spans, `0` owner-thread guard violations, `0` errors, valid `1280x720` `screenshotPNG`s).

## JOB-10: Quiet-host sweeps, crossovers and Win32 x86 memory budgets

### Executor baseline (`JOB-02`, quiet host)

`fntech3_jobs_tests.exe --bench-json` (`20` logical CPUs, 32-bit x86):

| Case | 0w med (us) | 1w med (us) | 2w med (us) | 4w med (us) | 8w med (us) | 4w / 8w speedup |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `dispatch_empty_0` | 0.10 | 0.10 | 0.10 | 0.10 | 0.00 | inline |
| `wake_join_1chunk` | — | 2.00 | 2.30 | 7.10 | 7.40 | wake floor |
| `wake_join_16chunks` | — | 4.50 | 5.10 | 7.40 | 21.30 | wake floor |
| `work_4k_g64_light` | 19.20 | 23.20 | 28.00 | 36.80 | 63.00 | `0.52× / 0.30×` (serial) |
| `work_16k_g256_med` | 398.40 | 201.00 | 139.70 | 93.40 | 82.20 | **`4.27× / 4.85×`** |
| `work_64k_auto_hvy` | 5480.90 | 2171.30 | 1515.50 | 920.90 | 660.50 | **`5.95× / 8.30×`** |

### Per-producer crossover and worker scaling (`JOB-04`..`JOB-09`)

1. **`JOB-04` `ResampleTexture` (`fntech3_resample_texture_tests --bench-json`):**
   Crossover locked at **`65,536` output px (`256x256`)** across 2w, 4w and 16w:
   `128x128` (`0.82×` @ 4w) stays serial; `256x256` hits `2.97×` (`124.4 -> 41.9 us`);
   `512x512` `6.91×` (`909.9 -> 131.7 us`); `1024x1024` `3.94×` @ 4w / `5.03×` @ 16w;
   `2048x2048` `3.90×` @ 4w / `5.43×` @ 16w; `4096x4096` `4.61×` @ 4w / `6.96×` @ 16w.
2. **`JOB-05` `R_SortDrawSurfs` (`fntech3_drawsort_tests --bench-json`, 12B x86 `drawSurf_t`):**
   Empty barrier floor (1 / 6 / 8 barriers): 1w `0.3 / 1.6 / 2.1 us`, 2w `0.4 / 4.7 / 5.5 us`,
   4w `0.4 / 15.7 / 25.6 us`, 8w `8.2 / 49.2 / 78.3 us`, 16w `62.1 / 376.2 / 461.1 us`.
   - `full_4pass_random`: `64` (`1.1 -> 44.6 us`, `0.03×`), `1,024` (`4.9 -> 59.1 us`, `0.08×`),
     `4,096` (`25.0 -> 82.5 us`, `0.30×`), `16,384` (`93.8 -> 137.7 us`, `0.68×`),
     `32,768` (`187.1 -> 221.8 us`, `0.84×`), `65,536` (`407.7 -> 374.8 us`, **`1.09×` @ 4w / `1.16×` @ 8w**),
     `131,072` (`849.4 -> 625.1 us`, **`1.36×` @ 4w / `1.39×` @ 8w**).
   - `realistic_q3` (3 active passes / 6 barriers): `4,096` (`30.1 -> 58.4 us`, `0.52×`),
     `16,384` (`110.7 -> 103.7 us`, `1.07×`), `131,072` (`837.2 -> 406.7 us`, **`2.06×` @ 4w**).
   - Live scene check: Q3 `q3dm17` emits `~645` drawsurfs/view (`10 us` sort, `6.7%` of `render.view`)
     and WolfET `goldrush` emits `~2,128` drawsurfs/view (`25–30 us` sort, `6.7%` of `render.view`),
     so `r_jobSortMinSurfs 32768` keeps every normal map on the faster fused serial sort.
     View gathering (`render.world_surfs`, `67–80%` of `render.view`) has a pure bounds-cull subset
     of `<100 us` over `600–2,066` surfaces — too small to pay for frozen-array copy + barrier + ordered merge.
3. **`JOB-06` Read-only world collision (`fntech3_cm_readonly_trace_tests --bench-json`):**

| Map (`scratch/worker`) | Rays | 0w med (us) | 2w med (us) | 4w med (us) | 8w med (us) | 16w med (us) | 4w / 8w / 16w speedup |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| Retail `q3dm7.bsp` (`11,200 B`) | 16 | 6.5 | 8.9 | 17.1 | 42.1 | 91.2 | `0.38× / 0.15× / 0.07×` |
| Retail `q3dm7.bsp` (`11,200 B`) | 32 | 17.3 | 13.3 | 22.9 | 71.0 | 114.2 | `0.76×` (`1.30×` @ 2w) |
| Retail `q3dm7.bsp` (`11,200 B`) | 64 | 52.4 | 18.0 | 35.1 | 57.1 | 160.7 | **`1.49×`** (`2.91×` @ 2w) |
| Retail `q3dm7.bsp` (`11,200 B`) | 256 | 302.0 | 117.6 | 112.3 | 108.7 | 165.6 | **`2.69× / 2.78× / 1.82×`** |
| Retail `q3dm7.bsp` (`11,200 B`) | 1,024 | 1064.3 | 493.1 | 411.2 | 283.0 | 246.2 | **`2.59× / 3.76× / 4.32×`** |
| Retail `q3dm7.bsp` (`11,200 B`) | 4,096 | 5845.1 | 2317.3 | 1478.5 | 1004.2 | 740.7 | **`3.95× / 5.82× / 7.89×`** |
| Synthetic 14×14+patch+terrain (`960 B`) | 4,096 | 5141.6 | 2154.5 | 1444.0 | 1122.7 | 823.0 | **`3.56× / 4.58× / 6.25×`** |

4. **`JOB-07` Spatial audio query batch (`fntech3_audio_world_cm_tests --bench-json`):**

| Retail BSP | Voices / rays | 0w p50 / p95 (us) | 2w p50 / p95 | 4w p50 / p95 | 8w p50 / p95 | 4w / 8w p95 speedup |
| --- | --- | ---: | ---: | ---: | ---: | --- |
| `q3dm7.bsp` | `4v / 21r` | `9.5 / 12.6` | `8.8 / 10.9` | `15.5 / 49.0` | `40.4 / 90.8` | `0.26× / 0.14×` (serial) |
| `q3dm7.bsp` | `8v / 40r` | `19.7 / 32.7` | `13.2 / 15.2` | `13.9 / 33.8` | `49.4 / 101.3` | `0.97× / 0.32×` (serial) |
| `q3dm7.bsp` | `16v / 76r` | `37.6 / 42.6` | `21.9 / 46.5` | `20.6 / 60.1` | `49.5 / 97.6` | `1.82×` p50 / `0.71×` p95 |
| `q3dm7.bsp` | `32v / 150r` | `80.9 / 84.7` | `52.8 / 90.0` | `48.3 / 83.6` | `58.6 / 96.6` | `1.68×` p50 / `1.01×` p95 |
| `q3dm7.bsp` | `64v / 308r` | `184.2 / 192.4` | `102.5 / 180.2` | `80.8 / 140.1` | `88.5 / 133.1` | **`1.37× / 1.45×`** (`2.28×` p50) |
| `q3dm7.bsp` | `128v / 600r` | `411.3 / 423.1` | `228.7 / 309.4` | `180.8 / 238.5` | `142.2 / 193.9` | **`1.77× / 2.18×`** (`2.89×` p50) |
| `q3dm17.bsp` | `64v / 296r` | `93.1 / 116.6` | `42.1 / 46.8` | `46.5 / 82.1` | `53.5 / 80.0` | **`1.42× / 1.46×`** (`2.49×` @ 2w) |
| `q3dm17.bsp` | `128v / 596r` | `189.3 / 205.6` | `105.5 / 145.9` | `87.4 / 127.8` | `87.6 / 120.2` | **`1.61× / 1.71×`** |

5. **`JOB-08` Server visibility batch (`fntech3_sv_vis_batch_tests --bench-json`):**

| Clients × entities | Direct serial (us) | Marshal serial (us) | Copy + Merge (us) | 4w total (us) | 8w total (us) | 4w vs Direct / Marshal |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| `4c × 216e` | 2.5 | 16.5 | `1.2 + 0.4` | 12.4 | 18.9 | `0.20× / 1.33×` |
| `8c × 469e` | 14.5 | 73.3 | `2.7 + 1.9` | 28.6 | 38.8 | `0.51× / 2.56×` |
| `12c × 445e` | 34.4 | 125.3 | `2.7 + 2.3` | 30.8 | 43.4 | **`1.12× / 4.07×`** |
| `16c × 434e` | 61.2 | 191.4 | `2.5 + 2.2` | 33.9 | 48.4 | **`1.81× / 5.65×`** |
| `32c × 453e` | 149.2 | 432.8 | `6.0 + 12.8` | 63.5 | 68.5 | **`2.35× / 6.81×`** |
| `32c × 901e` | 231.9 | 611.7 | `9.5 + 14.3` | 103.0 | 104.2 | **`2.25× / 5.94×`** |
| `64c × 462e` | 222.2 | 615.6 | `5.8 + 14.5` | 91.0 | 94.3 | **`2.44× / 6.76×`** |
| `64c × 880e` | 460.8 | 1202.8 | `16.4 + 36.5` | 159.2 | 150.2 | **`2.90× / 7.56×`** (`3.07×` @ 8w) |

6. **`JOB-09` Capture row conversion & bounded async MJPEG (`fntech3_capture_jobs_tests --bench-json`):**

| Resolution | Workers | BGR24 row p50 (us) | PNG prep p50 (us) | MJPEG owner stall p50 / p95 (us) | Stall cut | Burst FPS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `1280×720` | 0w | 423.9 (`1.00×`) | 116.6 (`1.00×`) | `2,489.2 / 2,536.9` | `0.0%` | 397.4 |
| `1280×720` | 2w | 191.3 (`2.22×`) | 40.8 (`2.86×`) | `827.8 / 1,279.3` | `-66.7%` | 309.6 |
| `1280×720` | 4w | **114.5 (`3.70×`)** | **29.6 (`3.94×`)** | **`703.3 / 1,102.0`** | **`-71.8%`** | **403.3** |
| `1920×1080` | 0w | 2026.4 (`1.00×`) | 541.8 (`1.00×`) | `11,442.8 / 13,674.5` | `0.0%` | 84.2 |
| `1920×1080` | 2w | 547.2 (`3.70×`) | 144.1 (`3.76×`) | `827.1 / 1,383.4` | `-92.8%` | **218.0 (`2.59×`)** |
| `1920×1080` | 4w | **296.1 (`6.84×`)** | **81.6 (`6.64×`)** | **`790.7 / 1,557.9`** | **`-93.1%`** | **211.4 (`2.51×`)** |

### Win32 x86 memory budgets and per-mode tuning recommendations

| Subsystem / resource | Bounded budget / measured RSS | Notes & Win32 x86 VA headroom |
| --- | --- | --- |
| `com_jobWorkers 0` (shipping default) | `0 B` pool / `0` threads (`+0.07` to `+0.17 MiB` binary RSS) | Zero queue, stack, or scratch allocation when disabled. |
| `com_jobWorkers 4` idle pool | `+0.26` to `+0.43 MiB` live RSS (`4 × 1 MiB` stack reserve) | Measured across GLx client (`+0.43 MiB`) and Q3/QL/WolfET dedicated servers (`+0.26–0.29 MiB`). |
| `JOB-06`/`JOB-07` collision scratch pool | `1,984 B` (`q3dm17`) to `11,200 B` (`q3dm7`) / participant (`56 KiB` at 5 participants) | Map-scoped, 64B-aligned, freed on `CM_ClearMap` / `Jobs_QuiesceForError`. |
| `JOB-08` server visibility workspace | `832 B` / client (`53.2 KiB` max for 64 clients) | Static module workspace; zero per-tick heap churn or `Q_longjmp` leaks. |
| `JOB-09` async capture ring | `cl_jobCaptureMaxPending 4`, `cl_jobCaptureMaxBytes 32 MiB` | Drain-then-sync fallback prevents unbounded RAM growth under slow disk. |
| `JOB-01` opt-in profiler ring | `65,536` spans = `+14.0–14.5 MiB` RSS (safe Win32 ceiling) | `262,144` spans (`~58.7 MiB` contiguous) failed `new(nothrow)` under Vulkan Win32 VA fragmentation (`droppedNoSlot`), establishing `65,536` spans as the safe Win32 Vulkan profiling ceiling. |
| Peak live process RSS | Client `210–558 MiB` (`q3` GLx/VK, `ql` GLx/VK, `wolfet`); Dedicated `66–93 MiB` | Leaves >1.4 GiB headroom inside Win32 x86 WOW64 address space. |

**Smallest safe opt-in configuration within noise of best result per mode:**
- **Loading:** `com_jobWorkers 4` (auto `min(4, cpus - 1)`), `r_jobResample` cutoff `65,536 px` (`256×256`), grain `8–32` rows (auto); real loading acceleration awaits `LOAD-02`/`LOAD-03`/`LOAD-05`/`LOAD-06`.
- **Live play & capture:** `com_jobWorkers 2..4` (8+ workers raise wake latency on small client batches and compete with GPU/audio threads); `r_jobSortMinSurfs 32768`, `s_jobAudioMinRays 64` (best on `>=32–64` concurrent occluded voices), `cl_jobCaptureRowMinPixels 262144` (`720p+`) + `cl_jobCapture 1` (`4` pending / `32 MiB`) for `720p`/`1080p` AVI recording.
- **Dedicated hosting:** `com_jobWorkers 4`, `sv_jobVisMinClients 4` (real win scales with busy multiplayer lobbies `>=12–64` clients; 8w adds negligible benefit over 4w below 64 clients × 880 entities).

## JOB-11: Paired live qualification, screenshot parity and rollback drills

### Client timedemo, listen server and WolfET paired trials

Four balanced alternating arms compared untouched baseline (`A: 6fe12921`),
integrated candidate default off (`B: 8acbcb26, 0w/off`), Rollback Drill #2
idle pool with all producers opted out (`C: 8acbcb26, 4w/off`), and combined
all-producers-on (`D: 8acbcb26, 4w/all-on` default cutoffs), plus forced-cutoff
arms (`E`: `s_jobAudioMinRays 1, sv_jobVisMinClients 1`; `F`: `r_jobSortMinSurfs 1`):

| Workload | Pairs (samples/arm) | Metric | A med | B med | C/E/F med | D med | B − A mean (95% CI) | D − B mean (95% CI) |
| --- | ---: | --- | ---: | ---: | ---: | ---: | --- | --- |
| Q3 `four` `vk` (`speeds 0`, 4-arm) | 10 (12,600 fr) | `ms/fr` | 1.048 | 1.179 | `C: 1.056` | 1.048 | `+0.111` (`[+0.008, +0.214]`)* | `-0.083` (`[-0.161, -0.004]`) |
| Q3 `four` `vk` (3-way recheck `A/J/B`) | 10 (12,600 fr) | `ms/fr` | 1.194 | 1.278 | `J: 1.266` | — | `+0.067` (`[-0.037, +0.170]`) | `B−J: +0.025` (`[-0.073, +0.124]`) |
| Q3 `four` `glx` (`speeds 0`, 4-arm) | 10 (12,600 fr) | `ms/fr` | 1.583 | 1.595 | `C: 1.619` | 1.627 | `-0.019` (`[-0.106, +0.068]`) | `+0.010` (`[-0.128, +0.149]`) |
| Q3 `q3dm17` 6b `vk` uncapped | 4 (1,639 fr) | `all ms` | 2.894 | 2.735 | `E: 2.509` | 2.784 | `-0.152` (`[-0.564, +0.261]`) | `+0.061` (`[-0.685, +0.807]`) |
| Q3 `q3dm17` 6b `vk` 125 fps | 4 (1,119 fr) | `all ms` | 2.462 | 2.248 | `E: 2.216` | 2.389 | `-0.488` (`[-1.794, +0.818]`) | `+0.174` (`[-0.140, +0.487]`) |
| WolfET `goldrush` `vk` (4-arm) | 3 (690 fr) | `all ms` | 1.887 | 2.152 | `F: 2.109` | 2.296 | `+0.228` (`[+0.130, +0.325]`)* | `+0.090` (`[-0.917, +1.096]`) |
| WolfET `goldrush` `vk` (3-way recheck) | 5 (1,150 fr) | `all ms` | 2.598 | 2.626 | `J: 2.280` | — | `+0.027` (`[-0.559, +0.612]`) | `B−J: +0.149` (`[-0.313, +0.611]`) |
| WolfET `goldrush` `glx` (4-arm) | 3 (690 fr) | `all ms` | 3.543 | 4.004 | `F: 4.091` | 3.604 | `+0.172` (`[-1.679, +2.024]`) | `-0.471` (`[-0.898, -0.045]`) |

*\*Follow-up note:* In the initial 4-arm Vulkan sweeps, `B` (`0w/off`) hit slightly higher first-half boost clocks on pairs 1–5 while `C` (`4w/off`) and `D` (`4w/all-on`) ran identical to `A` (`1.048–1.056 ms`). Extending with dedicated 3-way `A (6fe12921)` vs `J (0096572a)` vs `B (8acbcb26)` interleaved rechecks confirmed every `B − A`, `J − A`, and `B − J` 95% CI spans zero on both Q3 `four.dm_68` Vulkan (10 pairs) and WolfET `goldrush` Vulkan (5 pairs). On `four.dm_68` GLx, Rollback Drill #2 (`C − B`) is `+0.035 ms` (CI `[-0.052, +0.122]`, spans zero) with `+0.43 MiB` RSS for the 4 idle workers.

### Dedicated server paired trials (idle and active-bot loaded)

| Workload | Pairs (ticks/arm) | Metric | A / B med | D (`4w vis=1`) med | B − A or D − B mean (95% CI) | Excl. 0? |
| --- | ---: | --- | ---: | ---: | --- | --- |
| Q3 `q3dm17` 20 Hz idle (`prof=0`) | 5 (800) | `all ms` | `0.025 / 0.019` | `0.019` | `B−A: +0.003` (`[-0.026, +0.031]`); `D−B: -0.000` (`[-0.019, +0.019]`) | No |
| QL `campgrounds` 40 Hz idle (`prof=0`) | 5 (1,200) | `all ms` | `0.017 / 0.046` | `0.042` | `B−A: +0.009` (`[-0.008, +0.026]`); `D−B: +0.004` (`[-0.026, +0.034]`) | No |
| WolfET `goldrush` 20 Hz idle (`prof=0`) | 3 (300) | `all ms` | `0.080 / 0.120` | `0.080` | `B−A: +0.023` (`[-0.048, +0.095]`); `D−B: -0.013` (`[-0.173, +0.146]`) | No |
| Q3 `q3dm17` 20 Hz **12 bots** (`prof=0`) | 4 (640) | `all ms` | `3.934 / 3.844` | `3.834` | `B−A: +0.581` (`[-2.667, +3.829]`); `D−B: -0.366` (`[-3.671, +2.940]`) | No |
| Q3 `q3dm17` 20 Hz **12 bots** (`prof=2`) | 5 (800) | `send p95 us` | `B: 1580.7` | **`856.0`** | **`D−B: -610.2 us (-38.7%)`** (`[-1025.2, -195.1]`) | **Yes** |
| Q3 `q3dm17` 20 Hz **12 bots** (`prof=2`) | 5 (800) | `send p99 us` | `B: 2415.0` | **`1428.8`** | **`D−B: -986.2 us (-40.8%)`** (`[-1277.9, -694.6]`) | **Yes** |
| Q3 `q3dm17` 20 Hz **12 bots** (`prof=2`) | 5 (800) | `vis total ms` | `B: 89.6` | **`6.3`** | **`D−B: -83.01 ms (-93.0%)`** (`[-100.70, -65.32]`) | **Yes** |
| Q3 `q3dm17` 20 Hz **16 bots** (`prof=2`) | 5 (800) | `send p95 us` | `B: 1841.1` | **`945.0`** | **`D−B: -761.9 us (-42.9%)`** (`[-1069.2, -454.6]`) | **Yes** |
| Q3 `q3dm17` 20 Hz **16 bots** (`prof=2`) | 5 (800) | `send p99 us` | `B: 2967.7` | **`1553.0`** | **`D−B: -1414.7 us (-47.7%)`** (`[-2485.9, -343.6]`) | **Yes** |
| Q3 `q3dm17` 20 Hz **16 bots** (`prof=2`) | 5 (800) | `vis total ms` | `B: 121.4` | **`7.3`** | **`D−B: -116.13 ms (-93.6%)`** (`[-149.50, -82.76]`) | **Yes** |
| QL `campgrounds` 40 Hz **8 bots** (`prof=0`) | 4 (960) | `all ms` | `1.571 / 1.769` | `1.575` | `B−A: +0.203` (`[-0.260, +0.666]`); `D−B: -0.203` (`[-0.623, +0.217]`) | No |
| QL `campgrounds` 40 Hz **8 bots** (`prof=2`) | 5 (1,200) | `send p95 us` | `B: 1295.2` | **`1050.7`** | **`D−B: -236.9 us (-18.5%)`** (`[-295.1, -178.8]`) | **Yes** |
| QL `campgrounds` 40 Hz **8 bots** (`prof=2`) | 5 (1,200) | `send p99 us` | `B: 1425.3` | **`1206.1`** | **`D−B: -219.2 us (-15.4%)`** (`[-351.5, -86.9]`) | **Yes** |
| QL `campgrounds` 40 Hz **8 bots** (`prof=2`) | 5 (1,200) | `vis total ms` | `B: 85.4` | **`22.2`** | **`D−B: -57.22 ms (-72.2%)`** (`[-71.07, -43.37]`) | **Yes** |

Across all three loaded dedicated server workloads, full `server.frame` p95 deltas span zero (`+0.9%` on Q3 12b, `-5.5%` on Q3 16b, `-5.5%` on QL 8b) because serial `server.bot_frame` + `server.game_run_frame` dominate `75–85%` of tick CPU and must stay serial. Every `com_profile 2` trace recorded `0` dropped spans.

### Live engine `screenshotPNG` parity and rollback drills

Four separate-process arms (`serial_0w`, `parallel_4w_forced` with all 6 producer cvars `1` and `Min*=1`, `rollback1_global_0w` with `com_jobWorkers 0` overriding all producer cvars `1`, and `rollback2_optout_4w` with `com_jobWorkers 4` and all producer cvars `0`) were captured at `1280×720` (`r_fullscreen 0`, frozen clock `fixedtime 16`, `timescale 0`, `cg_draw2D 0`, `cg_drawGun 0`, `con_notifytime -1`) and archived under `.tmp/bench-phase3/screenshots/`:

| Target (`1280×720`, `921,600` px) | `parallel_4w_forced` vs `serial_0w` | `rollback1_global_0w` vs `serial_0w` | `rollback2_optout_4w` vs `serial_0w` | Identical PNG SHA-256 (all 4 arms) |
| --- | --- | --- | --- | --- |
| Q3 `four.dm_68` `vk` (RT=0) | `0` diff px · byte-identical | `0` diff px · byte-identical | `0` diff px · byte-identical | `b8b019065eaeecad...` |
| Q3 `four.dm_68` `glx` | `0` diff px · byte-identical | `0` diff px · byte-identical | `0` diff px · byte-identical | `c17d16c2f2e695c9...` |
| QL `mcsarges` `vk` (RT=0) | `0` diff px · byte-identical | `0` diff px · byte-identical | `0` diff px · byte-identical | `e7be408f7cef03de...` |
| QL `mcsarges` `glx` | `0` diff px · byte-identical | `0` diff px · byte-identical | `0` diff px · byte-identical | `f0de8cfe227aa22f...` |

**Rollback drill checklist (3 / 3 PASS):**
1. **Global rollback (`com_jobWorkers 0`):** Zero worker threads, zero queue allocations, byte-identical screenshots across all 4 targets even when every producer cvar is set to `1`.
2. **Per-producer opt-out (`com_jobWorkers 4`, all producer cvars `0`):** Byte-identical screenshots across all 4 targets, zero timing regression vs `0w` (`four.dm_68` GLx `C − B` `+0.035 ms`, CI `[-0.052, +0.122]`; Q3 12b ded `C − B` spans zero), `+0.26–0.43 MiB` idle pool RSS.
3. **Forced startup failure & 100-cycle lifecycle stress:** `fntech3_jobs_tests` (`0.70 s`), `fntech3_jobs_c_tests` (`0.02 s`), and `fntech3_job_scope_lifecycle_tests` (`3.25 s`) confirm clean inline fallback on allocation/thread-creation failure, exact-once pin/DLL unload, `Q_longjmp` error quiesce, and 100-cycle lifecycle stress with zero leaked pins, groups, or bytes.

### Per-producer rollout decision matrix

| Task | Producer & cvar | Cutoff / limit | Shipping default | Decision & rationale |
| --- | --- | --- | ---: | --- |
| `JOB-02`/`10`/`11` | Global engine pool (`com_jobWorkers`) | `0` serial, `-1` auto `min(4, cpus-1)`, `1..16` | `0` | **Keep `0` default.** Zero default regression proven on Windows x86; promote only after Linux CI/sanitizers, low-core hosts and `LOAD-05`/`06` qualify. |
| `JOB-04` | Renderer `ResampleTexture` (`r_jobResample`) | `65,536` px (`256×256`) | `0` | **Retain off by default** (verified renderer-pool harness; real-map resample `<0.4%` of map load). |
| `JOB-05` | View draw sort (`r_jobSortDrawSurfs`) | `r_jobSortMinSurfs 32768` | `0` | **Retain serial on normal maps, opt-in `0` default.** Normal maps emit `400–2,200` surfs (`10–30 us` fused serial); wins only `>=32k–64k` surfs. View gathering stays serial. |
| `JOB-06` | Read-only world collision (`CM_WorldTrace*`) | `>=32–64` rays | On-demand | **Qualified shared service.** Bit-exact across 8 profile rule sets & retail BSPs; zero overhead when unused; `3.95×–7.89×` on `q3dm7.bsp`. |
| `JOB-07` | Spatial audio queries (`s_jobAudioTraces`) | `s_jobAudioMinRays 64` | `0` | **Opt-in for voice-heavy scenes (`com_jobWorkers 2..4`), keep `0` default.** Bit-exact OpenAL Soft loopback PCM & `1.37×–2.18×` p95 at 64–128 voices; live 6-bot listen stays within noise. |
| `JOB-08` | Server visibility (`sv_jobVisibility`) | `sv_jobVisMinClients 4` | `0` | **Opt-in for busy 12–64p MP hosts (`com_jobWorkers 4`), keep `0` default.** Cuts live `send_client_messages` p95 by `18.5%–42.9%` (CIs excl. 0) and scales `2.90×–3.07×` at `64c×880e`, but total `server.frame` p95 stays within noise and Linux/multi-host checks stay open. SP strictly serial. |
| `JOB-09` | Capture encoding (`cl_jobCapture`, `cl_jobCaptureRowParallel`) | `262,144` px / `4` pending / `32 MiB` | `0` | **Opt-in for 720p/1080p AVI capture (`com_jobWorkers 2..4`), keep `0` default.** `3.70×–6.84×` row conversion and `-93.1%` 1080p MJPEG owner stall with zero dropped frames; pending Linux/sanitizer & low-core qualification. |

Because no worker or producer control ships enabled by default, player guides (`docs/GAMES.md`, `docs/README.md`, release README templates) do not require default-behavior changes.

## Untested scope and unrelated pre-existing issues

- **Untested scope (explicitly not claimed here):**
  - Linux x86/x86_64/ARM64 CI builds and TSan/ASan/UBSan sanitizer runs (blocked on `main` by the pre-existing Linux Vulkan issues below; multi-compiler Win32 MSVC/Clang/MinGW32 GCC 0-warning checks passed).
  - Full CMake and Make end-to-end builds on Linux/macOS (`CMakeLists.txt` and `Makefile` carry full target parity).
  - Low-core (`2–4` logical CPU) hosts, oversubscribed dedicated servers, and macOS portable harness.
  - Live runtime trials for the remaining thirteen profiles outside `q3`, `ql`, and `wolfet` (`mohaa` was exercised in `JOB-01`..`JOB-04`; automated tests cover all 16 profiles including SP serial-only snapshot guarantees).
  - Live end-to-end AVI disk recording under physical slow storage (covered synthetically via slow-storage and write-failure injection in `fntech3_capture_jobs_tests`).
  - Cold OS disk-cache map loads and curated 4× PBR `q3dm1` archive (tracked under `LOAD-01`..`LOAD-09`).
- **Unrelated pre-existing issues discovered (not introduced by `JOB-01`..`JOB-11`):**
  1. `code/renderervk/rt/rt_vulkan.c:14` uses `#include "../renderercommon/tr_q3_ihv_model_surface.h"` (`cfdee450`), which breaks Linux GCC compilation of `fnql_vk_x86.so` in GitHub Actions.
  2. `code/renderervk/vk.c:9173` references `s_vkColorAttachmentChanges` outside `#ifdef USE_VULKAN_RT` (`709fc6b7`), breaking `-Dvulkan-rt=false`.
  3. `code/renderervk/shaders/spirv/shader_data.c` and `shader_reflection.json` are out of date on `main` per `build_shaders.py --check`.
  4. Six pre-existing Python test failures on untouched `main`: `tests/curl_disconnect_cleanup_tests.py`, `tests/gamestate_budget_wire_tests.py`, `tests/glx/glx_runtime_sweep_tests.py`, `tests/macos_support_source_tests.py`, `tests/server_user_move_tests.py` / `tests/stvef_sp_user_move_tests.py`, and `tests/webpak_source_tests.py`.
  5. A non-Steam 2014 web-era Quake Live copy on the host triggered an `ACCESS_VIOLATION` in `SV_SetConfigstring` (`code/server/sv_init.cpp:187`); legitimate Steam retail Quake Live (`pak00.pk3`, `bin.pk3`, retail DLLs) ran cleanly across every client and dedicated server trial.
