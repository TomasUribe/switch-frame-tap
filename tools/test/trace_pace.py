"""Replay displayed pictures under both pacing policies, offline.

Uses a C99 compiler (CC or cc) and the viewer's pacing.h. The ready times
and render costs are held fixed. This cannot model unobserved evictions,
refresh phase, OS wake-up latency or input-to-display delay.
"""
import argparse
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from sft_trace import distribution, read_trace


def replay(exe, frames):
    # Only measured ABBA blocks. Use one continuous history even at the
    # original toggle points, since each pass now has a fixed setting.
    if any(r["phase"] for r in frames):
        frames = [r for r in frames if r["phase"] in range(1, 5)]
    if len(frames) < 2 or len({(r["width"], r["height"], r["vsync"]) for r in frames}) != 1:
        raise ValueError("expected at least two frames at one resolution and vsync setting")
    if any(r["ui"] for r in frames):
        raise ValueError("close the viewer menu during the measurement")
    lines = [str(len(frames))]
    for f in frames:
        lines.append("{} {} {} {} {}".format(f["seq"], f["header_us"], f["age_us"],
                                               f["ready_us"], f["show_us"] - f["draw_us"]))
    proc = subprocess.run([str(exe)], input="\n".join(lines) + "\n", text=True, stdout=subprocess.PIPE)
    if proc.returncode:
        raise ValueError("expected a single continuous stream in decode order")
    outputs = [[], []]
    for line in io.StringIO(proc.stdout):
        smooth, i, show, delay = map(int, line.split())
        outputs[smooth].append((show, show - frames[i]["header_us"], delay))
    result = []
    for smooth, output in enumerate(outputs):
        gaps = [f[0] - p[0] for p, f in zip(output, output[1:])]
        result.append(dict(smooth=smooth, shown=len(output), dropped_in_model=len(frames)-len(output),
                           over50=sum(g > 50000 for g in gaps), over80=sum(g > 80000 for g in gaps),
                           over100=sum(g > 100000 for g in gaps), display=distribution(gaps),
                           pc=distribution([f[1] for f in output]), wait=distribution([f[2] for f in output])))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inputs", type=Path, nargs="*")
    parser.add_argument("--selftest", action="store_true")
    args = parser.parse_args()
    if not args.inputs and not args.selftest:
        parser.error("provide a trace CSV or --selftest")
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / ("pace.exe" if os.name == "nt" else "pace")
        subprocess.run([os.environ.get("CC", "cc"), "-std=c99", "-Wall", "-Wextra", "-Werror",
                        "-O2", str(HERE / "trace_pace.c"), "-o", str(exe)], check=True)
        if args.selftest:
            rows = []
            for i in range(240):
                lag = 20000 if i % 10 == 5 else 0
                t = 33333 * i + lag
                rows.append(dict(phase=0, seq=i, header_us=t, age_us=14000 + lag,
                                 ready_us=t+3000, draw_us=t+3100, show_us=t+4100,
                                 width=1280, height=720, vsync=1, ui=0))
            off, on = replay(exe, rows)
            assert off["over50"] == 24 and on["over50"] < 3
            assert on["shown"] == 240 and off["wait"]["max_ms"] == 0
            assert on["pc"]["p50_ms"] > off["pc"]["p50_ms"]
            print("same-input pacing model OK")
        results = []
        for index, path in enumerate(args.inputs, 1):
            try:
                with path.open(encoding="utf-8-sig", newline="") as stream:
                    results.append(replay(exe, list(read_trace(stream))))
            except (OSError, ValueError) as exc:
                parser.error(f"cannot replay input {index}: {exc}")
        if results:
            print(json.dumps(results, indent=2))


if __name__ == "__main__":
    main()
