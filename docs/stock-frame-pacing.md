# Measuring frame pacing and capture overhead

The target is lower capture overhead and fewer irregular frame intervals when a game is busy.
The pacing changes leave the existing CPU, GPU and memory clock settings intact. Video-engine
clock management and the optional memory boost are unchanged. Verify stock-clock behavior on the target
console. A saved profile or a running clock service can change the operating point.

## Performance in the desktop app

Open the viewer normally. Press **Esc** or click **Settings**, then choose
**Performance**. Use the mouse or press Tab to move between categories and
controls, Up/Down to select a row and Left/Right to choose a preset.

- **Low latency** enables hardware decoding, requests faster frame transfer
  on Windows and macOS, enables USB batching and turns smooth pacing off.
  It preserves an explicit choice to use Switch GPU events.
- **Standard** restores the platform's default decoder (GPU on Windows,
  CPU on macOS), disables direct display, mapping and both USB options,
  and shows each frame as soon as it arrives.
- **Custom settings** appears when the individual controls differ from
  both presets. Hardware decoding and Smooth pacing are shared with Display.

The viewer saves changes in `viewer.ini`. Switching decoders while streaming
takes effect at the next keyframe. The presets leave resolution, clocks,
Vsync, upscaling, picture adjustments and audio volume alone.

**Switch GPU events** is an experimental request for compatible Switch
modules. It enables batching too. Turn off events to keep batching, or
turn off batching to disable both. USB options have no effect on network
streams. The batching status reflects the latest video packet with or
without combined audio. It cannot confirm whether the Switch driver used
an event or fell back to polling.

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
| `f618062` | Console candidate with stage timings, combined USB support and optional present events |
| `1532b0d` | Candidate B with the capture-off comparison and per-viewer GPU event negotiation |
| `49dc4fb` | Viewer with the optional Windows and macOS paths and updated host tests |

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

## Separate the effect of the worker, USB and viewer

Use one game and repeat a similar route. Keep resolution, quality, audio, display settings
and clock profiles fixed. Pick a fresh trace filename for each launch. The commands below
assume the viewer is in the current directory. On Windows use `SwitchFrameTap.exe` in its place.

```sh
./raw-view --app --no-dock --frame-trace separate.csv --pace-ab 45 --report
./raw-view --app --no-dock --frame-trace combined.csv --pace-ab 45 --usb-batch --report
python3 tools/sft_trace.py separate.csv combined.csv
python3 tools/sft_trace.py --by-phase combined.csv
python3 tools/test/trace_pace.py combined.csv
```

- Start with gameplay already visible. The timer starts at the first display pick and
  continues through loading and reconnects. There are four warmup seconds and four equal
  blocks with Smooth pacing off, on, on and off. The original preference resumes at the
  end. The viewer closes the trace, requests one report if specified and keeps streaming.
  A plain `--frame-trace` without `--pace-ab` records until exit. A trace never replaces
  an existing file. Use a private writable directory for diagnostics.
- `--usb-batch` asks a compatible console to send H.264 and stereo 48 kHz PCM in one
  payload. This takes two USB writes instead of four when both are present. It leaves
  the video bitstream and PCM samples intact. Negotiation is per connection. A plain
  key request revokes it. A delayed handoff can also revoke it, so the viewer can retry
  once after twelve separate audio packets. Confirm the actual combined count in the
  report. Both separate and combined packets are valid in the same stream. TCP and UVC
  do not use the extension. Staging the next video while the previous transfer is in
  flight is independent of this switch.
- The existing `config/switch-frame-tap/stream-any-core.txt` marker lets the capture
  worker prefer core 3 and also run on cores 0–2. Try it separately, keeping USB mode
  fixed. Add the file on the SD card, reboot, repeat the test and check for
  `VIC worker: may run on any core` in the current boot. A busy game can compete for
  those cores. Check the **game** interval tail alongside the **post** tail. Remove the
  marker and reboot to undo the test, assuming `stream_any_core` was originally off.
- On perf5, compare `--usb-batch` against `--gpu-events` on the same game scene. The
  latter requests batching and experimental GPU fence notifications over USB. It
  sends `SFTE` after `SFTB` in a single key request. Use a matching module and viewer.
  The older experimental module can fall back to separate PCM with this longer
  request. A plain key request, a long USB stall or a disconnect clears the request.
  The independent `config/switch-frame-tap/present-events.txt` marker persists until
  removed and rebooted. Leave it absent when comparing the two modes.
  The capture worker can wait for up to 60 ms after collecting the previous encode.
  Completion still requires a syncpoint read. An unsupported or failing wait falls
  back to polling for that session. Inspect `requested`, `active`, `attempts`,
  `fallback` and reads per frame. Only the blocking present-fence loop counts reads.
  Check the game and post tails, actual thread CPU time and console age together.

### Measuring game output with capture stopped

Keep the same game running in a safe, repeatable scene with fixed camera and
settings. Close the USB viewer, leave it closed for 20 seconds, then reconnect
with the desired options. Wait at least 15 seconds after gameplay resumes before
requesting a report. An unresponsive USB transfer can delay actual detachment.

The paired `probe` line counts game queueBuffer calls in two 10-second windows.
One starts two seconds after detachment. The other starts two seconds into the
next active stream. The existing present hook remains installed throughout.
Startup and teardown are outside both windows. A missing line means no usable
pair was observed. The probe rejects a different process, an early reattach,
an expired baseline, a gap over 250 ms or incomplete coverage of either end.
It cannot detect scene or clock changes. Repeat in alternating order to separate
capture cost from variation in gameplay.

The `load` line uses the capture worker's run ticks across cores and its elapsed
time between successful samples. It excludes other threads and driver work
elsewhere. Core changes compare consecutive sample locations and can miss
intermediate migrations. The reader reports CPU time per sample and the fraction
of one core used over the sampled interval.

### Interpreting the extra measurements

The console's `delays` line covers post intervals in (50, 500] ms. Longer interruptions
are counted separately. The full histogram includes both. `selected50` compares selected
game frames and can include deliberate skips. `capture50` counts high age at capture.
`wake5` counts intervals in which at least one 250 µs polling sleep took over 5 ms.
`vic25`, `encode25` and `transfer25` count elapsed windows longer than 25 ms. Counters
overlap. The worst and most recent intervals include time spent in the previous USB
drain, audio processing and send, reporting, header and post. Encode time includes
other work and time waiting to be scheduled. The final NVENC wait only measures the
remaining wait. A fence can belong to a frame replaced by a fresher selection.

The CSV contains **shown** frames. The local reader excludes warmup and restoration
when comparing blocks, and breaks interval series at sequence resets, display setting
changes and phase boundaries. It keeps gaps above 500 ms and reports their count.
Header gaps describe the packets of the shown frames. Sequence holes can also result
from queue drops. Durations run from header arrival to payload completion, decoder entry,
decoder completion, display pick, draw start and return from SDL. The separate console
age ends near header send. `age_plus_pc` is a partial estimate. It omits input, game
simulation, part of transport and monitor scanout.

At 20 fps even a regular game produces intervals around 50 ms. Check `display_fps`,
the actual console `game` histogram and the longer tails. For adjacent shown sequence
numbers with valid ages, `selected_estimate` subtracts the change in console age from
the header arrival interval. `extra_gap` is the display interval minus that estimate.
Positive values show a growth in delay. A threshold of one or two 60 Hz periods is a
fixed comparison scale. These estimates exclude nonpositive source intervals and still
include transport jitter, differences in clock rates and any skipped game presents.

The optional replay needs a C99 compiler. It feeds the same decoded frames and measured
render costs through the actual viewer pacing function in both modes. Its results are
predictions. It cannot recover missing frames or reproduce scheduling or a monitor's
refresh phase. Use a continuous stream without resolution or viewer menu changes.

### Codec size and quality experiment

Run `python3 tools/test/bench_codecs.py --fps 30` and repeat at 60. This optional test
requires FFmpeg with libx264, libx265, MJPEG, SSIM and ffprobe. It uses the checked-in
720p clip, verifies frame counts and a lossless timing control, and reports packet
sizes and SSIM against the decoded YUV reference. Example software results follow.

| Codec | Setting | 30 fps Mb/s | 30 fps SSIM | 60 fps Mb/s | 60 fps SSIM |
| --- | --- | ---: | ---: | ---: | ---: |
| AVC | QP 20 | 11.89 | 0.9843 | 18.70 | 0.9870 |
| HEVC | QP 20 | 6.61 | 0.9836 | 10.55 | 0.9873 |
| Intra AVC | QP 20 | 68.34 | 0.9931 | 136.79 | 0.9930 |
| MJPEG | q 4 | 32.47 | 0.9765 | 64.99 | 0.9765 |

These are individual operating points on one scene. QP values across encoders are
not equivalent quality targets. The experiment measures neither hardware encoder speed
nor the performance of a different codec on a Switch. The current console commands,
negotiation, decoding and recording paths use H.264.

For a 1920×1080 comparison the test can also enable CABAC and 8×8 transform
support, which the console's 1080p sequence and picture headers already signal.
The script checks these fields in every lossy AVC configuration with FFmpeg's
`trace_headers` filter. The remaining encoding decisions still belong to x264.

```sh
python3 tools/test/bench_codecs.py --fps 30 --source clip1080 --avc-high
python3 tools/test/bench_codecs.py --fps 30 --source pattern1080 --avc-high
```

`clip1080` enlarges the repository clip with bicubic filtering. Its source detail
is unchanged. `pattern1080` uses a moving FFmpeg testsrc2 chart generated at
1920×1080. Both runs compare 200 frames against the corresponding uncompressed
reference. Example results at 30 fps with one reference frame and no B frames
for the inter encoders are below.

| Software encoder | Setting | Enlarged clip Mb/s | SSIM | Motion chart Mb/s | SSIM |
| --- | --- | ---: | ---: | ---: | ---: |
| AVC High | QP 20 | 15.50 | 0.9834 | 14.81 | 0.9988 |
| HEVC | QP 20 | 10.07 | 0.9853 | 20.43 | 0.9965 |
| Intra AVC High | QP 20 | 103.95 | 0.9924 | 21.89 | 0.9996 |
| MJPEG | q 4 | 52.55 | 0.9835 | 20.12 | 0.9963 |

The bitrate ordering changes between these inputs. Compare the full quality
sweep and bytes per frame, then measure hardware encode and decode time on the
actual devices before choosing a codec.

### Windows decoder and readback

The Windows viewer can reuse NV12 buffers when reading frames back from D3D11VA.
The pool follows the coded allocation size, including padding, and preserves the
visible size. The FIFO holds references until the display thread is finished. A
driver that rejects a prepared destination gets the usual FFmpeg allocation path.
There is still a GPU-to-host copy.

To compare two viewer executables on the same Windows PC, use the following from the
repository root. The older executable needs `--frame-trace`. Try `--height 720` or
`--qp 24` separately. Use the same executable twice with `--software-after` to compare
hardware and single-thread software decoding.

```sh
python tools/test/bench_readback.py path/to/before.exe path/to/after.exe --height 1080 --qp 20
```

The test uses FFmpeg and ffprobe to create one temporary H.264 sample from the same
clip. It runs A/B/B/A with dummy audio and video output. The first ten frames are
warmup. Only sequence numbers shown on all four passes are compared. Each line
reports decoded-frame time including any hardware readback. `--pixel-test` accepts
the optional Windows build of [nv12_pool_test.c](../tools/test/nv12_pool_test.c)
linked against libavcodec and libavutil. It compares visible Y and UV rows directly
against the standard transfer from each hardware surface. The default host suite
checks buffer ownership and resizing without a GPU.

### Windows display without a round trip to system memory

Open **Settings → Performance → Direct3D 11 direct display**, or run
`SwitchFrameTap.exe --app --gpu-events --d3d11-direct` on Windows. The two
options are independent. The latter is local to this viewer and requires D3D11VA,
SDL's Direct3D 11 renderer, neutral picture controls and upscaling off. Confirm
`H.264 (D3D11 direct)` in the viewer log. Turn off direct display to use the usual
readback path. Adjusting the picture or enabling upscaling temporarily uses
readback. Restoring neutral settings requests direct display again. A driver
or renderer that cannot share the device also falls back to readback.

The decoder and SDL use one multithread-protected device. The display thread
copies the visible NV12 region from the decoder array into a shader-readable
texture on the GPU. A recorded D3D11 command list converts limited-range BT.709
to RGB, retaining the resulting SDL texture for redraws. The pass does no
sharpening or scaling. Cropping, rotation, overlays and presentation still go
through SDL. Recording keeps the original compressed data.

The direct path is asynchronous. `ready_us` now means the decoder submitted
the frame, and `show_us` is still the return from SDL presentation. A shorter
CPU interval alone cannot establish a reduction in physical display latency.

For a synchronized comparison, build [d3d11_direct_test.c](../tools/test/d3d11_direct_test.c)
using the same Windows headers, SDL2, libavcodec, libavutil and system libraries
as the Windows viewer. Pass a video-only SFTR v2 file to the test executable.
The `--pixel-test` option of [bench_readback.py](../tools/test/bench_readback.py)
can also run it with a generated sample. The test alternates the first path to
draw the same hardware frame, waits for a GPU completion query after the draw,
then compares displayed RGB. It excludes setup and target recreation from
timings. Compare the two **first** measurements together and the two **second**
ones together. The first access may still wait for the decoder. The hidden window
does not measure scanout, input latency or a physical display.

## VideoToolbox on macOS

Use **Settings → Performance → VideoToolbox mapping** to enable mapping and
hardware decoding together. For a single launch, the macOS viewer also
accepts the same USB, timing and frame trace options. Quit
the app before using `open` so the new process receives the options.

```sh
open -a "Switch Frame Tap" --args --vt-map
open -a "Switch Frame Tap" --args --vt-map --gpu-events
```

`--vt-map` requests VideoToolbox for this launch. The display thread maps
an NV12 frame for reading only after it has passed the pacing and freshness
checks. The map replaces FFmpeg's intermediate frame copy. SDL still uploads
the planes. Picture adjustments use their own buffer and Metal reads the
planes before the viewer releases the map. A failed map retries that same
picture with the usual transfer and turns mapping off for the session.
The existing decoder fallback remains available. `--software` takes priority
over the mapping request. Changing the decoder in Settings still works.
Launching the app normally restores the saved decoder preference.

On a Mac with the [build dependencies](../tools/raw-recv/build-macos.sh),
run the following command from the repository root. It builds for the
current architecture. No Switch is required.

```sh
SFT_MACOS_TEST=1 bash tools/raw-recv/build-macos.sh 0.7.26-test1
```

This checks the bundle and runs the native Core Video buffer test, a mixed
PCM/H.264 replay and a pacing trace through the packaged viewer. The buffer
test compares the visible planes at 1920×1080 and 1918×1078, including a
forced mapping error and release of the source reference. On non-Apple
hosts the same test uses a memory-backed stand-in. To check real hardware
decoding, replay a local recording with `--file clip.sft --paced --seconds 10
--vt-map` and look for `VideoToolbox mapped NV12` on stderr. Report the
renderer and decoder actually used when comparing timings.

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

Omit `--after` to measure the current commit. The initial PC suite passed 30 checks on
the control and 35 on `d1d4bbe`. The separate AddressSanitizer and UBSan runs covered
the new capture helpers, viewer pacing, threaded playback and H.264 replay on the host.
