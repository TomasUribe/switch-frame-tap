# Frame pacing with stock console clocks

The target is lower capture overhead and fewer irregular frame intervals when a game is busy.
This branch changes no CPU, GPU or memory clock settings. The upstream video-engine clock
management and optional memory boost are unchanged. Hardware validation is still needed.

## What changed

- The capture worker waits for the game to publish a frame. It rechecks the sequence under the
  publisher's lock. A pending encode can still be collected while idle. A blocked send counts
  against the 50 ms deadline. After a fence wait that overlapped a send or new presents, a
  single bounded rescan can pick a newer frame if its fence confirms completion.
- A failed in-place mapping falls back to copying **the current frame**. Other slots stay
  eligible for direct reads. A transient failure backs off for 30 uses of the affected slot.
  A zero mapping base can be valid at a nonzero offset, as noted in upstream
  [#57](https://github.com/TomasUribe/switch-frame-tap/issues/57) and
  [105d00b](https://github.com/TomasUribe/switch-frame-tap/commit/105d00b5bb7f038018cb8761aa963191d14d5237).
  The final VIC address must still be nonzero, aligned and in range.
- VIC and NVENC flush the configuration and commands they use. A frame sent straight to the
  encoder skips two passes over the unrelated diagnostic buffer. The distinct-picture hash
  runs only for the diagnostic that requests it. A stale encoder picture index avoids an
  early driver call. A matching index still requires a successful fence and a fresh status read.
- The desktop viewer keeps timing and dynamic-resolution crop data with the queued frame.
  **Smooth pacing remains off by default.** When enabled, its rolling target uses the time
  a decoded picture became available. Renderer waits do not train the target. After warmup
  it can absorb recurring bursts while ignoring the two largest delays in 128 samples.
  A wait ends at its deadline or once five successors are queued. The margin above the median
  and each individual deliberate wait are capped at 80 ms. This does not cap total latency.
  Use the default mode for more immediate input.

## Revisions and builds

| Revision | Use |
| --- | --- |
| `11501c8` | Original upstream checkout on the 0.7.26 line |
| `19ed84c` | Control A, original streaming behavior plus console measurements and the report reader |
| `perf/stock-frame-pacing` | Candidate B, including the same console measurements |

Build both modules from separate clean checkouts using the same toolchain. See
[reference dependencies](../ref/README.md) and [the module build](../tier4/applet-mitm/build.sh).
The test binaries used Atmosphère 1.12.2 (`4e3f3703`), libnx `b156b477` and devkitA64 GCC 15.2.
The Windows x64 build used [the Windows script](../tools/raw-recv/build-windows.sh),
Zig 0.16.0, SDL 2.32.10, libusb 1.0.30 and the minimal FFmpeg 8.1 build.

## Results from this PC

The table compares the **desktop viewer** in `19ed84c` and `d1d4bbe` with Smooth pacing on.
The loopback benchmark below injected the same stalls into both viewers. Counts are totals
over three trials. Times in milliseconds are medians of the three per-trial measurements.
PC latency starts at header arrival and ends when the software presentation call returns.

| Input | Viewer | Frames shown | Gap p95 | Gap p99 | Worst gap | PC latency p50 | PC latency p95 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 60 fps | A | 1,027 / 1,260 | 33.81 | 33.97 | 50.60 | 80.72 | 100.02 |
| 60 fps | B | 1,260 / 1,260 | 17.79 | 19.80 | 38.90 | 84.10 | 91.97 |
| 30 fps | A | 630 / 630 | 33.95 | 59.40 | 69.99 | 78.75 | 94.04 |
| 30 fps | B | 630 / 630 | 34.67 | 48.37 | 64.12 | 87.31 | 93.86 |

The candidate improved the longest intervals on this trace. The cost was higher median
PC latency, especially at 30 fps, where p95 spacing also rose slightly. With pacing **off**
in a separate single run on the same injected stalls, both viewers showed 408 of 420 frames
at 60 fps and 210 of 210 at 30 fps. With pacing enabled and the artificial stalls removed,
both viewers showed every frame in one more run per rate. The PC experiment bypasses the
Switch module entirely.

Three narrower checks cover the proposed console changes.

- In a simulated 600-frame rotation with a shared zero-base mapping and three offsets,
  two slots stayed direct (400 frames) and one copied (200 frames). In the original
  control path a failed first pin disabled direct reads for the session.
- In the encoder test, 64 stale picture-index samples incurred no driver fence reads.
  The matching sample still required a fence read and a fresh status check.
- For a streamed NV12 P-frame without overlays, the changed cache operations requested
  159,744 bytes in the original code. The new requests total 1,848 bytes (1,552 bytes
  of VIC configuration, 24 VIC command words and 50 encoder command words). This counts
  requested ranges in the source only. It excludes other flushes, cache-line rounding
  and image data. It does not predict total memory traffic or frame rate.

## Console comparison

1. Use a compatible, working 0.7.26 installation. Keep a backup of the entire installation
   including `atmosphere/contents/0100000000000C20/exefs.nsp` and `config/switch-frame-tap/`.
   This is experimental system software. A fault can freeze the console or prevent a normal boot.
2. With the console off, change only the C20 module above. Keep the launcher, overlay,
   manager, game version and save point identical. Reboot between builds. To roll back,
   power down and restore the original file from your own backup.
3. Use stock clock profiles with **Faster memory while streaming** disabled
   (`memory_boost = 0`). Keep the same handheld or docked mode, resolution, quality,
   connection, audio and viewer settings. A pre-existing `stream-copy.txt` forces the copy
   path on both builds. Record whether it was present. Use the same new viewer with
   Smooth pacing off for both console builds.
4. Warm up once, then replay the same demanding scene for at least 120 seconds per run.
   Alternate A/B and B/A to limit warmup and thermal bias. Repeat at least three times per
   build. Save each report while still in the scene using **Settings → Help → Report a
   problem → Save report**. Take one report at the end of each run. The transfer itself can
   perturb later frames. Compare USB and network in separate runs.
5. To test the viewer alone, keep the console build fixed. Repeat with Smooth pacing on
   and off. Watch input response alongside frame spacing. Lower display jitter can cost
   extra buffering. For the game's own performance, compare with streaming disabled as well.

## Read the results

```sh
python3 tools/sft_perf.py control.txt candidate.txt
python3 tools/sft_perf.py --all --json control.txt candidate.txt
```

The reader uses only the Python standard library. A run ID such as `2.3` means the third
session in the second input. It defaults to the latest session per file and replaces
cumulative snapshots of the same session. Raw reports can contain connection details,
paths and settings. Share the numeric summary when possible.

| Metric | Interpretation |
| --- | --- |
| `game` | Intervals between presents observed at the console's queue, including frames capture skipped |
| `post` | Intervals between successful payload submissions to USB or TCP on the console |
| `view` / `view+` | Intervals between returns from SDL_RenderPresent, with pacing off / on. The physical monitor can differ |
| `Skip/min` | Presents skipped per minute, including deliberate selection of a fresher frame |
| `Read ms` / `Age ms` | Average console read plus cache work and average time from present to header send |
| `Direct` / `PinFail` | Direct VIC submissions and failed attempts. These may include in-flight work |

Compare p95, p99, gaps longer than 50 and 100 ms per 1,000 intervals and the maximum.
Percentiles use 1 ms upper bounds. `100*` includes every gap over 99 ms. Counts and maxima
remain uncapped. Each stage uses its own clock. The viewer starts a new interval history
on a frame-number rollback or a change of pacing mode. A console snapshot covers its
current stream. Menus, loading screens and reconnects can all change the results.

If the game itself slows down, compare its present rate and interval tails first. If
only post intervals deteriorate, inspect read times, pin failures, GPU waits and transport
times. If only the viewer deteriorates, inspect delivery, decoding, display sync and the
optional pacing setting. These measurements help localize stalls without proving their cause.
A clock sample covers one moment in the run. The setting alone cannot rule out an external
clock profile. The UVC webcam path has no new cadence snapshot.

## Repeat the PC checks

Run from the repository root on Linux with the dependencies in
[the test script](../tools/run_pc_tests.sh). The optional benchmark needs both revisions in
the local Git history and loopback port 9950 available.

```sh
bash tools/run_pc_tests.sh
gcc -std=c99 -O2 tools/raw-recv/pacing_test.c -o /tmp/sft-pace
/tmp/sft-pace --bench
python3 tools/test/bench_pacing.py --before 19ed84c --after d1d4bbe
python3 tools/test/bench_pacing.py --pacing-off --repeats 1
python3 tools/test/bench_pacing.py --steady --repeats 1
```

The loopback test builds both viewers in temporary directories with identical timing
probes and uses the checked-in H.264 packets, software decoding and SDL's dummy video
driver. It adds seeded 9–19 ms source ages, a delay up to 94 ms every 1.6 seconds and
bursts spaced at least 5 ms apart. The first second of each eight-second run is excluded.
The test alternates order, prints one JSON record per trial and measures wall time on the
host. It exercises the PC pipeline. It cannot measure a physical Switch, USB bus, Wi-Fi,
GPU decoder or display.

Omit `--after` to measure the current commit. The default PC suite passed 30 checks on
the control and 35 on the candidate. The separate AddressSanitizer and UBSan runs covered
the new capture helpers, viewer pacing, threaded playback and H.264 replay on the host.
