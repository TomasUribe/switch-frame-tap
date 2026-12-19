#!/usr/bin/env python3
"""Compare console pacing logs locally. Only numeric metrics and known labels leave the parser."""
import argparse
import json
import re
import sys
from pathlib import Path

SUMMARY = re.compile(
    r"nvstream: (\d+) frames sent in (\d+) ms -> (\d+(?:\.\d+)?) fps "
    r"\(game presented (\d+(?:\.\d+)?) fps, (\d+) presents skipped\), (\d+) encodes with errors")
CADENCE = re.compile(
    r"nvstream cadence (progress|report|session): (control|perf\d+) (USB|TCP) (\d+x\d+) "
    r"((?:[a-z0-9_]+=\d+ )+)gaps/.*?: game ((?:\d+/){5}\d+) post ((?:\d+/){5}\d+)\b")
VIEW = re.compile(r"viewer cadence: smooth=([01]) gaps/.*?: ((?:\d+/){5}\d+)\b")
CLOCK = re.compile(r"nvstream age split avg us: .*CPU (\d+) MHz, memory (\d+) MHz")
USB_SAMPLE = re.compile(r"nvstream USB per frame avg us: wait for the previous transfer (\d+), "
                        r"audio (\d+) \((\d+) sends\), header (\d+), post (\d+)")
ANY_CORE = "VIC worker: may run on any core (stream_any_core = 1, a test)"
BREAKDOWN = re.compile(r"nvstream (delays|notify|load|probe|spike (?:worst|latest)) start_ms=(\d+) "
                       r"([a-z0-9_]+=-?\d+(?: [a-z0-9_]+=-?\d+)*)$")
DELAY_FIELDS = ("late", "interrupted", "selected50", "capture50", "wake5", "vic25", "encode25",
                "transfer25", "audio_packets", "combined")
SPIKE_FIELDS = ("frame", "gap", "selected", "age", "capture", "fence", "wake", "vic", "prepare", "overlap",
                "nvwait", "copy", "drain", "audio", "report", "header", "post", "core", "idle", "ran", "wall")
NOTIFY_FIELDS = ("requested", "active", "polls", "attempts", "fallback")
LOAD_FIELDS = ("ran_us", "wall_us", "samples", "core_changes")
PROBE_FIELDS = ("window_ms", "idle_frames", "live_frames", "idle_p99", "live_p99", "idle_max_us", "live_max_us")
COUNTERS = ("start_ms", "ms", "sent", "presented", "skipped", "errors", "direct",
            "pin_fail", "read_us", "age_us", "work50")
INTERVALS = ("gaps", "p95_ms", "p99_ms", "over50", "over100", "max_us")
DETAILS = (
    (r"per frame avg us: read\+flush (\d+)\s+VIC (\d+)\s+NVENC (\d+)\s+copy (\d+)\s+usb (\d+)",
     ("read_us", "vic_us", "nvenc_us", "copy_us", "transport_us")),
    (r"in place: (\d+) frames, (\d+) pin failures", ("direct", "pin_fail")),
    (r"console latency, .*?avg (\d+) us, max (\d+) us", ("age_us", "max_age_us")),
    (r"per-stage max us: .*?; (\d+) frame\(s\) over 50 ms", ("work50",)),
    (r"NVENC polls: (\d+) fence reads, (\d+) skipped", ("fence_reads", "tag_misses")),
    (r"present wait: (\d+) waits, (\d+) encode polls, (\d+) timeouts .*?, (\d+) fresher picks",
     ("waits", "polls", "timeouts", "refreshed")),
)


def cadence(m):
    phase, build, link, size, fields, game, post = m.groups()
    items = dict(pair.split("=") for pair in fields.split())
    row = {key: int(items[key]) for key in COUNTERS}
    row.update(phase=phase, build=build, link=link, size=size)
    for name, values in (("game", game), ("post", post)):
        row[name] = dict(zip(INTERVALS, map(int, values.split("/"))))
    if row["ms"]:
        row["game_fps"] = row["presented"] * 1000 / row["ms"]
        row["sent_fps"] = row["sent"] * 1000 / row["ms"]
    return row


def parse(lines):
    """Return one observation per session. Progress snapshots are cumulative."""
    rows = []
    details = None
    size = None
    view = None
    incomplete = False
    progress = None
    boost = None
    any_core = False
    for line in lines:
        # The report appends the previous boot and the viewer's own logs.
        # Neither is another session from this boot.
        if line.startswith(("===== last.txt", "===== log.prev", "===== end", "===== viewer.")):
            break
        if line.startswith("console: part of its log"):
            incomplete = True
        if ANY_CORE in line:
            # The log can start after worker initialization. Silence is
            # inconclusive. A request does not prove an actual migration.
            any_core = True
        if m := re.match(r"^memory_boost\s*=\s*([01])\s*$", line):
            boost = int(m[1])
        if m := VIEW.match(line):
            view = dict(zip(INTERVALS, map(int, m[2].split("/"))), smooth=bool(int(m[1])))
        if "nvstream" not in line:
            continue
        if m := BREAKDOWN.search(line.rstrip()):
            if rows and rows[-1].get("start_ms") == int(m[2]) and rows[-1]["phase"] in ("session", "report"):
                fields = {"delays": DELAY_FIELDS, "notify": NOTIFY_FIELDS, "probe": PROBE_FIELDS,
                          "load": LOAD_FIELDS}.get(m[1], SPIKE_FIELDS)
                values = dict(re.findall(r"([a-z0-9_]+)=(-?\d+)", m[3]))
                if all(k in values for k in fields):
                    rows[-1][m[1].replace(" ", "_")] = {k: int(values[k]) for k in fields}
            continue
        # Read existing clock samples only when preceded by the matching
        # progress snapshot. A report may start halfway through a session.
        if progress is not None and (m := CLOCK.search(line)):
            progress["clock_sample"] = dict(ms=progress["ms"], cpu_mhz=int(m[1]), memory_mhz=int(m[2]))
            continue
        if progress is not None and progress["link"] == "USB" and (m := USB_SAMPLE.search(line)):
            progress["usb_window"] = dict(ms=progress["ms"], drain_us=int(m[1]), audio_us=int(m[2]),
                                          sends=int(m[3]), header_us=int(m[4]), post_us=int(m[5]))
        progress = None
        if m := re.search(r"nvstream: encoding (\d+x\d+)", line):
            size = m[1]
            details = None
        elif m := SUMMARY.search(line):
            details = dict(phase="session", build="legacy", sent=int(m[1]), ms=int(m[2]),
                           sent_fps=float(m[3]), game_fps=float(m[4]), skipped=int(m[5]), errors=int(m[6]))
            if size:
                details["size"] = size
                size = None
            rows.append(details)
        elif m := CADENCE.search(line):
            row = cadence(m)
            # An instrumented session ends with the upstream summary followed
            # by the final histogram. Replace it, then replace its last sample.
            if (row["phase"] == "session" and details and details["build"] == "legacy"
                    and (details["sent"], details["ms"]) == (row["sent"], row["ms"])):
                rows.pop()
            if rows and rows[-1].get("start_ms") == row["start_ms"] and rows[-1]["build"] == row["build"]:
                earlier = rows.pop()
                for k in ("clock_sample", "usb_window"):
                    if k in earlier:
                        row[k] = earlier[k]
            if any_core:
                row["worker_any_core_requested"] = True
            rows.append(row)
            details = row if row["phase"] == "session" else None
            progress = row if row["phase"] == "progress" else None
        elif details is not None and "nvstream: " in line:
            for pattern, keys in DETAILS:
                if m := re.search("nvstream: " + pattern, line):
                    details.update(zip(keys, map(int, m.groups())))
                    break
    # Do not assign the viewer's current measurement to a previous session
    # if the console only sent a partial log or is running older firmware.
    if view and not incomplete and rows and rows[-1]["phase"] == "report":
        rows[-1]["view"] = view
    elif view:
        # The viewer can still save its own intervals without a console.
        # Keep them separate from any older summaries in the report.
        rows.append(dict(phase="report", build="viewer", view=view))
    if rows and rows[-1]["phase"] == "report" and "game" in rows[-1] and boost is not None:
        rows[-1]["memory_boost_setting"] = boost
    return rows


def show(rows):
    def fmt(x, scale=1):
        return "-" if x is None else f"{x * scale:.2f}"

    print("Run     Build    Sample    Link Size          s   Game/s   Sent/s  Skip/min   Errors  Read ms   Age ms   Direct  PinFail")
    for r in rows:
        if r["build"] == "viewer":
            print(f"{r['run']:<7} viewer   report    No matching live console sample")
            continue
        skips = r["skipped"] * 60000 / r["ms"] if r["ms"] else None
        print(f"{r['run']:<7} {r['build']:<8} {r['phase']:<9} {r.get('link', '-'):<4} "
              f"{r.get('size', '-'):<9} {r['ms']/1000:6.1f} {fmt(r.get('game_fps')):>8} "
              f"{fmt(r.get('sent_fps')):>8} {fmt(skips):>9} {r['errors']:8} "
              f"{fmt(r.get('read_us'), .001):>8} {fmt(r.get('age_us'), .001):>8} "
              f"{r.get('direct', '-'):>8} {r.get('pin_fail', '-'):>8}")
    if not any("game" in r or "view" in r for r in rows):
        print("Legacy summaries do not measure gaps. A work stall is not a frame interval.")
        return
    print("\nRun     Stage      Gaps   p95 ms   p99 ms   >50 ms   >100 ms   >50/1k   >100/1k    Max ms")
    for r in rows:
        for stage in ("game", "post", "view"):
            if stage not in r:
                continue
            d = r[stage]
            n = d["gaps"]
            p95, p99 = (str(d[k]) if d[k] < 100 else "100*" for k in ("p95_ms", "p99_ms"))
            rate50 = fmt(d["over50"], 1000 / n) if n else "-"
            rate100 = fmt(d["over100"], 1000 / n) if n else "-"
            label = "view+" if d.get("smooth") else stage
            print(f"{r['run']:<7} {label:<5} {n:9} {p95 if n else '-':>8} {p99 if n else '-':>8} "
                  f"{d['over50']:8} {d['over100']:9} {rate50:>8} {rate100:>9} "
                  f"{fmt(d['max_us'], .001) if n else '-':>9}")
    print("Post measures console submission. Percentiles use 1 ms bins. 100* includes all gaps above 99 ms.")
    if any("view" in r for r in rows):
        print("View measures returns from SDL_RenderPresent. View+ means Smooth pacing was enabled.")
    for r in rows:
        if r.get("worker_any_core_requested"):
            print(f"{r['run']} capture worker requested all cores with core 3 preferred")
        if u := r.get("usb_window"):
            print(f"{r['run']} USB window at {u['ms']/1000:.1f} s, mean us/frame "
                  f"drain {u['drain_us']}, audio {u['audio_us']} ({u['sends']} packets), "
                  f"header {u['header_us']}, post {u['post_us']}")
        if n := r.get("notify"):
            print(f"{r['run']} present events requested {n['requested']}, active {n['active']}, "
                  f"wait-loop reads {n['polls']}, event attempts {n['attempts']}, fallback {n['fallback']}")
        if (c := r.get("load")) and c["samples"] > 0 and c["wall_us"] > 0:
            print(f"{r['run']} capture thread {c['ran_us']/c['samples']:.1f} us/sample, "
                  f"{100*c['ran_us']/c['wall_us']:.2f}% of one core, "
                  f"{c['core_changes']} core changes between samples")
        if (p := r.get("probe")) and p["window_ms"] > 0:
            seconds = p["window_ms"]/1000
            print(f"{r['run']} game presents over {seconds:g} s each, detached / streaming "
                  f"{p['idle_frames']/seconds:.2f} / {p['live_frames']/seconds:.2f} fps, "
                  f"p99 {p['idle_p99']} / {p['live_p99']} ms, "
                  f"max {p['idle_max_us']/1000:.2f} / {p['live_max_us']/1000:.2f} ms")
        if d := r.get("delays"):
            print(f"{r['run']} {d['late']} post gaps in (50, 500] ms, {d['interrupted']} longer. "
                  f"Selected interval >50 ms in {d['selected50']}, capture age >50 in {d['capture50']}, "
                  f"fence sleep >5 in {d['wake5']}. VIC / encode window / transport >25 ms in "
                  f"{d['vic25']} / {d['encode25']} / {d['transfer25']}. Counts can overlap.")
            print(f"  Combined audio packets {d['combined']} / {d['audio_packets']}")
        for name in ("spike_worst", "spike_latest"):
            if v := r.get(name):
                times = " ".join(f"{k}={v[k]/1000:.2f}" for k in SPIKE_FIELDS[1:18])
                print(f"  {name[6:]} frame {v['frame']} (ms) {times}")
                idle = "unknown" if v["idle"] == 0xffffffff else f"{v['idle']/1000:.2f} ms"
                ran = "unknown" if v["ran"] == 0xffffffff else f"{v['ran']/1000:.2f} ms"
                print(f"    core {v['core']} idle {idle}, thread ran {ran}, wall {v['wall']/1000:.2f} ms")
        if c := r.get("clock_sample"):
            print(f"{r['run']} sampled at {c['ms']/1000:.1f} s, CPU {c['cpu_mhz']} MHz, memory {c['memory_mhz']} MHz")
        if r.get("memory_boost_setting"):
            print(f"{r['run']} has memory_boost enabled in config.ini. Check settings for a stock comparison.")
    if len({(r.get("size"), r.get("link")) for r in rows}) > 1:
        print("Check the resolution and connection before comparing these runs.")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("logs", type=Path, nargs="+", help="log.txt or saved viewer reports, in run order")
    ap.add_argument("--all", action="store_true", help="show all sessions per log instead of the most recent")
    ap.add_argument("--json", action="store_true", help="include raw counters in JSON")
    args = ap.parse_args()
    rows = []
    for i, path in enumerate(args.logs, 1):
        try:
            with path.open(encoding="utf-8-sig", errors="replace") as stream:
                runs = parse(stream)
        except (OSError, ValueError, KeyError):
            ap.error(f"cannot read performance data from input {i}")
        if not runs:
            ap.error(f"input {i} has no stream summary or cadence snapshot")
        for j, row in enumerate(runs, 1):
            if args.all or j == len(runs):
                rows.append(dict(run=f"{i}.{j}", **row))
    if args.json:
        json.dump(rows, sys.stdout, indent=2)
        print()
    else:
        show(rows)


if __name__ == "__main__":
    main()
