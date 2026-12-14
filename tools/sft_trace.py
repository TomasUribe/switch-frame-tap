#!/usr/bin/env python3
"""Summarize numeric --frame-trace files locally, with no video or reports."""
import argparse
import csv
import json
from collections import defaultdict
from pathlib import Path

STAMPS = "header_us payload_us decode_us ready_us pick_us draw_us show_us".split()
BASE = ("phase smooth seq width height key bytes age_us audio_us " + " ".join(STAMPS) +
        " depth skips underflows resyncs ui vsync").split()
WIRE = ["wire_bytes", "pcm_bytes", "batch"]


def read_trace(stream):
    reader = csv.reader(stream)
    names = next(reader, [])
    if names not in (BASE, BASE + WIRE):
        raise ValueError("unknown trace header")
    for row in reader:
        try:
            if len(row) != len(names):
                raise ValueError
            frame = dict(zip(names, map(int, row)))
            times = [frame[k] for k in STAMPS]
            if (times != sorted(times) or frame["phase"] not in range(6)
                    or frame["age_us"] < -1 or min(frame["width"], frame["height"]) < 1
                    or any(frame.get(k, 0) not in (0, 1) for k in ("smooth", "key", "batch", "ui", "vsync"))
                    or min(frame.get(k, 0) for k in ("seq", "bytes", "pcm_bytes", "wire_bytes")) < 0):
                raise ValueError
        except ValueError:
            raise ValueError(f"invalid or incomplete frame on line {reader.line_num}") from None
        yield frame


def distribution(us):
    if not us:
        return None
    ordered = sorted(us)
    # Nearest rank. Retain long tails and unrounded counts.
    return dict(n=len(us), max_ms=ordered[-1] / 1000, **{
        f"p{p}_ms": ordered[(p * len(ordered) - 1) // 100] / 1000 for p in (50, 95, 99)})


def summarize(frames, by_phase=False):
    frames = list(frames)
    ab = any(f["phase"] for f in frames)
    groups = defaultdict(list)
    resets = excluded = 0
    prev = None
    for f in frames:
        if ab and f["phase"] not in range(1, 5):
            excluded += 1
            prev = None
            continue
        # Pool like settings, without inventing a gap at block boundaries,
        # across size changes, or across a new stream's sequence restart.
        if prev and (f["seq"] <= prev["seq"] or f["header_us"] < prev["header_us"]
                     or f["show_us"] < prev["show_us"]):
            resets += 1
            prev = None
        if prev and any(prev[k] != f[k] for k in ("phase", "smooth", "width", "height", "vsync")):
            prev = None
        groups[(f["width"], f["height"], f["vsync"], f["smooth"],
                f["phase"] if by_phase else None)].append((prev, f))
        prev = f
    if not groups:
        raise ValueError("no measured frames")
    results = []
    for (w, h, vsync, smooth, phase), group in sorted(groups.items()):
        rows = [f for _, f in group]
        pairs = [(p, f) for p, f in group if p is not None]
        gaps = [f["show_us"] - p["show_us"] for p, f in pairs]
        arrivals = [f["header_us"] - p["header_us"] for p, f in pairs]
        long = [f for (p, f), gap in zip(pairs, arrivals) if gap > 80000]
        aged = [f for f in rows if f["age_us"] >= 0]
        # A game running at 20 fps naturally straddles the 50 ms threshold.
        # Approximate selected presents from relative durations. No shared
        # time origin is needed, but transport jitter and clock drift remain.
        selected = []
        extra = []
        for (p, f), arrival, gap in zip(pairs, arrivals, gaps):
            if f["seq"] != p["seq"] + 1 or min(p["age_us"], f["age_us"]) < 0:
                continue
            source_gap = arrival - (f["age_us"] - p["age_us"])
            if source_gap <= 0:
                continue
            selected.append(source_gap)
            extra.append(gap - source_gap)
        result = dict(width=w, height=h, vsync=vsync, smooth=smooth, phase=phase,
                      frames=len(rows), intervals=len(gaps), elapsed_ms=sum(gaps) / 1000,
                      display_fps=round(len(gaps) * 1000000 / sum(gaps), 3) if sum(gaps) else None,
                      selected_estimate=distribution(selected), extra_gap=distribution(extra),
                      extra_over_one_60hz=sum(g * 60 > 1000000 for g in extra),
                      extra_over_two_60hz=sum(g * 60 > 2000000 for g in extra),
                      over50=sum(g > 50000 for g in gaps), over80=sum(g > 80000 for g in gaps),
                      over100=sum(g > 100000 for g in gaps), over500=sum(g > 500000 for g in gaps),
                      ui=sum(f["ui"] for f in rows), keys=sum(f["key"] for f in rows),
                      seq_missing=sum(f["seq"] - p["seq"] - 1 for p, f in pairs),
                      underflows=sum(max(0, f["underflows"] - p["underflows"]) for p, f in pairs),
                      resyncs=sum(max(0, f["resyncs"] - p["resyncs"]) for p, f in pairs),
                      display=distribution(gaps), headers=distribution(arrivals),
                      headers_over80=len(long), keys_after_long=sum(f["key"] for f in long),
                      age_after_long=distribution([f["age_us"] for f in long if f["age_us"] >= 0]),
                      age=distribution([f["age_us"] for f in aged]),
                      age_plus_pc=distribution([f["age_us"] + f["show_us"] - f["header_us"] for f in aged]))
        for field, first, last in (("payload", "header_us", "payload_us"),
                                   ("decode_queue", "payload_us", "decode_us"),
                                   ("decode", "decode_us", "ready_us"),
                                   ("queue", "ready_us", "pick_us"),
                                   ("pacing", "pick_us", "draw_us"),
                                   ("draw", "draw_us", "show_us"),
                                   ("pc", "header_us", "show_us")):
            result[field] = distribution([f[last] - f[first] for f in rows])
        if "batch" in rows[0]:
            result.update(combined=sum(f["batch"] for f in rows),
                          with_audio=sum(f["pcm_bytes"] > 0 for f in rows))
        results.append(result)
    return dict(ab=ab, excluded=excluded, resets=resets, groups=results)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path, nargs="+")
    parser.add_argument("--by-phase", action="store_true", help="keep the four A/B blocks separate")
    args = parser.parse_args()
    results = []
    for i, path in enumerate(args.trace, 1):
        try:
            with path.open(encoding="utf-8-sig", newline="") as stream:
                results.append(summarize(read_trace(stream), args.by_phase))
        except (OSError, UnicodeError, csv.Error):
            parser.error(f"cannot read input {i}")
        except ValueError as exc:
            parser.error(f"input {i}: {exc}")
    print(json.dumps(results, indent=2))


if __name__ == "__main__":
    main()
