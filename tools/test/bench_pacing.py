#!/usr/bin/env python3
"""A/B the Linux viewers over loopback with real H.264 packets and synthetic delays.

Build both revisions in a temporary directory. Requires git history, Python
with tarfile's data filter, make, SDL2, libusb and FFmpeg development files.
No Switch or display is required. Times are software presentation times.
"""
import argparse
import io
import json
import math
import os
from pathlib import Path
import random
import re
import socket
import struct
import subprocess
import tarfile
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
HEADER = struct.Struct("<IHHIIIIII")


def build(path, revision):
    def git(*args):
        return subprocess.check_output(["git", *args], cwd=ROOT)

    ref = git("rev-parse", "--verify", "--end-of-options", revision + "^{commit}").decode().strip()
    tree = git("archive", ref, "tools/raw-recv", "common")
    with tarfile.open(fileobj=io.BytesIO(tree)) as archive:
        archive.extractall(path, filter="data")
    src = path / "tools/raw-recv/raw-view.c"
    code = src.read_text(encoding="utf-8")
    # Older versions only expose this setting via the menu. Use the same
    # switch and the same observation point in both temporary executables.
    if '"--smooth-pacing"' not in code:
        code = code.replace("g_paced = 1;", 'g_paced = 1;\n        else if (!strcmp(argv[i], "--smooth-pacing")) g_pacing = 1;')
    marker = "if (gap > w_gap) w_gap = gap;"
    if code.count(marker) != 1 or '"--smooth-pacing"' not in code:
        raise RuntimeError("viewer timing code changed, check the instrumentation point")
    trace = r'fprintf(stderr, "\nBENCH %lld %.5f %.5f\n", (long long)show->pts, gap, l);'
    src.write_text(code.replace(marker, marker + "\n                " + trace), encoding="utf-8")
    subprocess.run(["make", "-s", "-B", "ZEROCOPY=0", "raw-view"], cwd=src.parent,
                   stdout=subprocess.DEVNULL, check=True)
    return ref[:10], src.parent / "raw-view"


def packets():
    frames = []
    with (ROOT / "logs/m83-runI/stream-first10.sft").open("rb") as clip:
        while header := clip.read(HEADER.size):
            frames.append(clip.read(HEADER.unpack(header)[6]))
    return frames


def schedule(hz, seconds, stalls):
    rng = random.Random(4663 + hz + int(stalls))
    last = -1
    for i in range(seconds * hz):
        present = i / hz
        target = present + .009 + rng.random() * .010
        if stalls:
            phase = i % int(1.6 * hz)
            if phase < 4:
                target += .094 - .011 * phase
            if 15 <= phase < 24:
                target += .011 * rng.random()
        last = max(last + .005, target)
        yield present, last


def pct(values, rank):
    return round(sorted(values)[math.ceil(len(values) * rank / 100) - 1], 2)


def trial(viewer, hz, frames, args):
    rev, exe = viewer
    seq = list(schedule(hz, args.seconds, not args.steady))
    cmd = [str(exe), "--net", "127.0.0.1", "--software", "--seconds", str(args.seconds + .6)]
    if not args.pacing_off:
        cmd.append("--smooth-pacing")
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software", SDL_AUDIODRIVER="dummy",
               XDG_DATA_HOME=str(exe.parent), XDG_CONFIG_HOME=str(exe.parent), XDG_STATE_HOME=str(exe.parent))
    slip = []
    with socket.socket() as srv, tempfile.TemporaryFile() as log:
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", 9950))
        srv.listen(1)
        srv.settimeout(8)
        with subprocess.Popen(cmd, env=env, cwd=exe.parent, stderr=log, stdout=subprocess.DEVNULL) as viewer_proc:
            try:
                conn, _ = srv.accept()
                with conn:
                    conn.settimeout(3)
                    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    t0 = time.perf_counter() + .08
                    for i, (source, arrival) in enumerate(seq):
                        payload = frames[i % len(frames)]
                        time.sleep(max(0, t0 + arrival - time.perf_counter()))
                        slip.append((time.perf_counter() - t0 - arrival) * 1000)
                        age = int((arrival - source) * 1e6)
                        conn.sendall(HEADER.pack(0x52544653, 2, 6, 1280, 720, age, len(payload), 0, i) + payload)
                    viewer_proc.wait(timeout=5)
            finally:
                if viewer_proc.poll() is None:
                    viewer_proc.kill()
            log.seek(0)
            text = log.read().decode(errors="replace")
    # Discard the first second for renderer and decoder startup.
    rows = [(int(i), float(gap), float(pc)) for i, gap, pc in
            re.findall(r"BENCH (\d+) ([\d.]+) ([\d.]+)", text) if int(i) >= hz]
    if viewer_proc.returncode or not rows or " 0 not decoded, 0 lost" not in text:
        raise RuntimeError(text[-1200:])
    gaps = [r[1] for r in rows]
    pc = [r[2] for r in rows]
    return dict(revision=rev, hz=hz, stalls=not args.steady, smooth=not args.pacing_off,
                expected=len(seq) - hz, shown=len(rows), gap95_ms=pct(gaps, 95), gap99_ms=pct(gaps, 99),
                worst_ms=pct(gaps, 100), over50=sum(g > 50 for g in gaps), over100=sum(g > 100 for g in gaps),
                pc50_ms=pct(pc, 50), pc95_ms=pct(pc, 95), sender_slip_max_ms=pct(slip, 100))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--before", default="19ed84c")
    ap.add_argument("--after", default="HEAD")
    ap.add_argument("--repeats", type=int, default=3)
    ap.add_argument("--seconds", type=int, default=8)
    ap.add_argument("--steady", action="store_true", help="jitter without the injected stalls")
    ap.add_argument("--pacing-off", action="store_true", help="run both viewers with Smooth pacing off")
    args = ap.parse_args()
    if args.repeats < 1 or args.seconds < 3:
        ap.error("need at least one repeat and three seconds per run")
    frames = packets()
    with tempfile.TemporaryDirectory() as tmp:
        a = build(Path(tmp) / "a", args.before)
        b = build(Path(tmp) / "b", args.after)
        for k in range(args.repeats):
            for hz in (60, 30):
                order = (b, a) if (hz == 60) != bool(k % 2) else (a, b)
                for viewer in order:
                    print(json.dumps(trial(viewer, hz, frames, args)), flush=True)


if __name__ == "__main__":
    main()
