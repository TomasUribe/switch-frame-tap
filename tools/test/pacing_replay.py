"""Replay real NVENC packets through the live FIFO with simulated header ages."""
import csv
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
HEADER = struct.Struct("<IHHIIIIII")


def write_stream(path):
    packets = []
    with (ROOT / "logs/m83-runI/stream-first10.sft").open("rb") as src, path.open("wb") as dst:
        for i in range(10):
            magic, version, flags, w, h, _, length, _, seq = HEADER.unpack(src.read(HEADER.size))
            # A burst, one stale picture, a missing age and a centered crop.
            age = (8000, 25000, 850000, 19000, 8000, 38000, 16000, 0, 9200, 11000)[i]
            crop = (960 << 16) | 540 if i % 2 else 0
            if crop:
                flags |= 32 | 64
            packets.append(((magic, version, flags, w, h, age, length, crop), seq, src.read(length)))
        # Reconnect once, then let the PTS index wrap while frame-threaded.
        for group in range(33):
            for fields, seq, payload in packets:
                dst.write(HEADER.pack(*fields, max(0, group - 1) * 10 + seq))
                dst.write(payload)


def replay(viewer):
    with tempfile.TemporaryDirectory() as tmp:
        clip = Path(tmp) / "paced.sft"
        trace = Path(tmp) / "frames.csv"
        write_stream(clip)
        env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software",
                   SDL_AUDIODRIVER="dummy", XDG_DATA_HOME=tmp, XDG_CONFIG_HOME=tmp, XDG_STATE_HOME=tmp)
        run = subprocess.run([str(viewer), "--file", str(clip), "--paced", "--smooth-pacing",
                              "--software", "--threads", "2", "--seconds", "9", "--report", "--rec-dir", tmp,
                              "--frame-trace", str(trace), "--pace-ab", "1"],
                             cwd=tmp, env=env, capture_output=True, text=True, errors="replace", timeout=30)
        log = run.stderr
        assert run.returncode == 0, log
        summary = re.search(r"(\d+) packets, (\d+) decoded, (\d+) shown, (\d+) skipped .*?, (\d+) not decoded, (\d+) lost", log)
        assert summary, log
        packets, decoded, shown, _, bad, lost = map(int, summary.groups())
        assert packets >= decoded >= shown > 0 and bad == lost == 0, log
        assert "new stream session" in log and "re-sent frames not shown" in log, log
        assert "console latency (present -> header sent)" in log, log
        with trace.open(newline="") as f:
            rows = [{k: int(v) for k, v in row.items()} for row in csv.DictReader(f)]
        # The preference in this test is on. ABBA overrides it only for phases 1 to 4.
        phases = [r["phase"] for r in rows]
        assert sorted(set(phases)) == list(range(6)) and sorted(phases) == phases
        assert phases.count(5) == 1
        for r in rows:
            assert r["smooth"] == (1, 0, 1, 1, 0, 1)[r["phase"]], r
            assert r["audio_us"] == -1 and r["bytes"] > 0, r
            ticks = [r[k + "_us"] for k in ("header", "payload", "decode", "ready", "pick", "draw", "show")]
            assert ticks == sorted(ticks), r
        assert any(r["age_us"] == -1 for r in rows)
        assert not any(r["age_us"] == 850000 for r in rows)
        report, = Path(tmp).glob("switch-frame-tap-report-*.txt")
        saved = report.read_text(encoding="utf-8", errors="replace")
        assert re.search(r"viewer cadence: smooth=0 .*?: [1-9]\d*/", saved), saved[:500]
        result = subprocess.check_output([sys.executable, str(ROOT / "tools/sft_perf.py"), "--json", str(report)])
        sample, = json.loads(result)
        assert sample["build"] == "viewer" and not sample["view"]["smooth"] and sample["view"]["gaps"] > 0
        old = trace.read_bytes()
        again = subprocess.run([str(viewer), "--file", str(clip), "--paced", "--software",
                                "--frame-trace", str(trace), "--pace-ab", "1", "--seconds", "1"],
                               cwd=tmp, env=env, capture_output=True, timeout=15)
        assert b"frame trace disabled" in again.stderr and trace.read_bytes() == old
        for args in (["--pace-ab", "1"], ["--pace-ab", "2.5"], ["--pace-ab", "601"],
                     ["--file", str(clip), "--frame-trace", str(trace)]):
            invalid = subprocess.run([str(viewer), *args], cwd=tmp, env=env, capture_output=True, timeout=5)
            assert invalid.returncode == 2, args
        print(summary.group())


if __name__ == "__main__":
    replay(Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / "tools/raw-recv/raw-view")
