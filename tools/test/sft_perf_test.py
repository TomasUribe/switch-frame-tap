"""Check both the module's actual log format and older reports."""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from sft_perf import parse


def snapshot(phase, elapsed=10000, sent=588, start=123):
    source = (ROOT / "tier4/applet-mitm/source/applet_mitm_nv.cpp").read_text(encoding="utf-8")
    log = source.split('LogLine("   nvstream cadence ', 1)[1].split('",\n', 1)[0]
    fmt = "nvstream cadence " + re.sub(r'"\s*"', '', log).replace("%llu", "%d")
    line = fmt % (phase, "USB", 1280, 720, start, elapsed, sent, 600, 12, 0, 572, 1,
                  430, 12345, 1, 599, 17, 20, 0, 0, 20100, 587, 23, 100, 8, 2, 111789)
    assert len(line) < 480
    return "[    23.456]    " + line + "\n"


def main():
    old = ROOT / "logs/m96-runX-applet-mitm.log"
    with old.open(encoding="utf-8", errors="replace") as f:
        rows = parse(f)
    assert len(rows) == 4 and rows[1]["sent"] == 8253 and rows[1]["skipped"] == 2864
    assert rows[1]["work50"] == 347 and "post" not in rows[1]
    live = snapshot("progress", 5000, 290) + snapshot("report")
    rows = parse(live.splitlines())
    assert len(rows) == 1 and rows[0]["phase"] == "report"
    assert rows[0]["sent_fps"] == 58.8 and rows[0]["game_fps"] == 60
    assert rows[0]["post"]["p99_ms"] == 100 and rows[0]["post"]["max_us"] == 111789
    assert rows[0]["game"]["over50"] == 0 and rows[0]["post"]["over100"] == 2
    clock = "[    22.500]    nvstream age split avg us: ... CPU 1020 MHz, memory 1331 MHz"
    timed, = parse(["memory_boost = 0", snapshot("progress", 5000), clock, snapshot("report")])
    assert timed["clock_sample"] == dict(ms=5000, cpu_mhz=1020, memory_mhz=1331)
    assert timed["memory_boost_setting"] == 0
    assert "clock_sample" not in parse([clock, snapshot("report")])[0]
    assert "clock_sample" not in parse([snapshot("progress"), clock, snapshot("report", start=888)])[1]
    worker = "[    10.000] VIC worker: may run on any core (stream_any_core = 1, a test)"
    usb = ("[    22.500]    nvstream USB per frame avg us: wait for the previous transfer 42, "
           "audio 9 (1170 sends), header 316, post 52")
    capture, = parse([worker, snapshot("progress", 5100), clock, usb, snapshot("report")])
    assert capture["worker_any_core_requested"] is True
    assert capture["usb_window"] == dict(ms=5100, drain_us=42, audio_us=9, sends=1170, header_us=316, post_us=52)
    partial, = parse([snapshot("report"), "===== last.txt", worker, usb])
    assert "worker_any_core_requested" not in partial and "usb_window" not in partial
    assert "usb_window" not in parse([snapshot("progress"), usb, snapshot("report", start=987)])[1]
    source = (ROOT / "tier4/applet-mitm/source/applet_mitm_nv.cpp").read_text(encoding="utf-8")
    def breakdown(kind, values):
        log = source.split('LogLine("   nvstream ' + kind + ' ', 1)[1].split('",', 1)[0]
        fmt = "nvstream " + kind + " " + re.sub(r'"\s*"', '', log).replace("%llu", "%d")
        line = fmt % values
        assert len(line) < 480
        return "[    23.457]    " + line + "\n"
    delays = breakdown("delays", (123, 7, 1, 2, 4, 3, 1, 2, 3, 520, 411))
    spike = breakdown("spike", ("worst", 123, 57, 84539, 33333, 81220, 66123, 62000, 54000,
                                1800, 740, 4231, 67, 91, 31, 465, 0, 200, 91, 3, 1002, 417, 84553))
    notify = breakdown("notify", (123, 1, 1, 8400, 600, 0))
    probe = breakdown("probe", (123, 10000, 293, 280, 41, 49, 52221, 60765))
    load = breakdown("load", (123, 331010, 10001234, 279, 23))
    sample, = parse([snapshot("report"), delays, spike, notify, probe, load])
    assert sample["probe"]["idle_frames"] == 293 and sample["probe"]["live_max_us"] == 60765
    assert sample["load"]["ran_us"] == 331010 and sample["load"]["samples"] == 279
    assert "probe" not in parse([snapshot("session", start=222), probe])[0]
    assert "load" not in parse([snapshot("progress"), load])[0]
    assert sample["notify"]["active"] == 1 and sample["notify"]["polls"] == 8400
    assert sample["delays"]["combined"] == 411 and sample["spike_worst"]["wake"] == 54000
    assert sample["spike_worst"]["core"] == 3 and sample["spike_worst"]["ran"] == 417
    assert "delays" not in parse([snapshot("report", start=555), delays])[0]
    assert "spike_worst" not in parse([snapshot("report"), spike[:-18]])[0]
    assert "delays" not in parse([snapshot("report"), delays, snapshot("report", start=555)])[-1]
    end = ("nvstream: 588 frames sent in 10000 ms -> 58.8 fps (game presented 60.0 fps, "
           "12 presents skipped), 0 encodes with errors\n" + snapshot("session")
           + "nvstream: NVENC polls: 31 fence reads, 89 skipped while waiting for the picture index\n")
    view = "viewer cadence: smooth=1 gaps/p95ms/p99ms/>50ms/>100ms/maxus (p capped at 100 ms): 578/22/64/7/1/119000\n"
    report = view + "===== config.ini =====\nprivate_text=hidden\n" + live + end + snapshot("report", start=823)
    report += "===== log.prev.txt (the end of the last boot's log) =====\n" + end
    rows = parse(report.splitlines())
    assert len(rows) == 2 and rows[0]["phase"] == "session" and rows[0]["tag_misses"] == 89
    assert rows[1]["phase"] == "report" and rows[1]["start_ms"] == 823
    assert "view" not in rows[0] and rows[1]["view"]["smooth"] and rows[1]["view"]["max_us"] == 119000
    assert "view" not in parse((view + end).splitlines())[0]
    assert parse([view])[0]["build"] == "viewer"
    partial = parse(["console: part of its log follows", view, snapshot("report")])
    assert len(partial) == 2 and "view" not in partial[0] and partial[1]["build"] == "viewer"
    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / "private_name.txt"
        path.write_text(report, encoding="utf-8-sig")
        cmd = [sys.executable, str(ROOT / "tools/sft_perf.py"), str(path)]
        output = subprocess.check_output(cmd + ["--json"], text=True)
        assert "private" not in output and "hidden" not in output
        assert len(json.loads(output)) == 1 and json.loads(output)[0]["run"] == "1.2"
        table = subprocess.check_output(cmd + ["--all"], text=True)
        assert "1.1" in table and "1.2" in table and "100*" in table
        path.write_text(snapshot("session", 0, 0).split(" post ")[0], encoding="utf-8")
        assert subprocess.run(cmd, capture_output=True).returncode != 0
    print("Current and legacy cadence logs, cumulative snapshots, previous boot and JSON OK")


if __name__ == "__main__":
    main()
