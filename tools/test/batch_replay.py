"""Exercise the real threaded viewer with legacy and combined audio, no USB device."""
import csv
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

from pacing_replay import HEADER, ROOT


def mixed_stream(path):
    expected = bytearray()
    sizes = {}
    with (ROOT / "logs/m83-runI/stream-first10.sft").open("rb") as src, path.open("wb") as dst:
        packets = []
        for _ in range(10):
            fields = HEADER.unpack(src.read(HEADER.size))
            packets.append((fields, src.read(fields[6])))
        # Keep sequence and tone continuous over the test. A damaged frame
        # every ten pictures would create artificial 16 ms holes in the audio.
        for i in range(150):
            (magic, ver, flags, w, h, age, length, crop, _), video = packets[i % len(packets)]
            assert len(video) == length and flags & 2
            pcm = b"".join(struct.pack("<hh", v, v) for v in
                           (int(8000 * math.sin(2 * math.pi * 440 * (i * 800 + k) / 48000))
                            for k in range(800)))
            if not i:
                # A damaged trailer must never be submitted to FFmpeg or the audio mixer.
                dst.write(HEADER.pack(magic, 2, 512, w, h, age, 12, crop, 0) + b"\xff" * 12)
            if (i // 30) % 2:
                dst.write(HEADER.pack(magic, ver, 8, 48000, 2, 0, len(pcm), 0, i) + pcm)
                body = video
            else:
                flags = (flags & ~2) | 512
                body = video + bytes(-length % 4) + pcm + struct.pack("<I", length)
            dst.write(HEADER.pack(magic, ver, flags, w, h, age, len(body), crop, i) + body)
            expected.extend(video)
            sizes[i] = length, len(body)
    return bytes(expected[:sum(sizes[i][0] for i in range(10))]), sizes


def replay(viewer):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        clip, trace, raw, mp4 = (root / n for n in ("mix.sft", "frames.csv", "video.h264", "out.mp4"))
        expected, sizes = mixed_stream(clip)
        env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software",
                   SDL_AUDIODRIVER="dummy", XDG_DATA_HOME=tmp, XDG_CONFIG_HOME=tmp,
                   XDG_STATE_HOME=tmp, APPDATA=tmp, LOCALAPPDATA=tmp)
        result = subprocess.run([str(viewer), "--software", "--file", str(clip), "--paced", "--seconds", "2",
                                 "--frame-trace", str(trace), "--h264", str(raw), "--usb-batch", "--mp4", str(mp4)],
                                cwd=tmp, env=env, capture_output=True, text=True, errors="replace", timeout=20)
        log = result.stderr
        assert result.returncode == 0 and "invalid combined payload" in log, log
        n = re.search(r"(\d+) packets, \d+ decoded, .*? 0 not decoded, 0 lost", log)
        assert n and int(n.group(1)) >= 32, log
        data = raw.read_bytes()
        assert len(data) >= len(expected) and data == (expected * (len(data) // len(expected) + 1))[:len(data)]
        with trace.open(newline="") as f:
            rows = [{k: int(v) for k, v in r.items()} for r in csv.DictReader(f)]
        assert {r["batch"] for r in rows} == {0, 1}, log
        for row in rows:
            assert row["pcm_bytes"] == 3200 and row["batch"] == ((row["seq"] // 30) % 2 == 0), row
            assert (row["bytes"], row["wire_bytes"]) == sizes[row["seq"]], row
            assert (row["header_us"] == row["audio_us"]) == bool(row["batch"]), row
        checker = viewer.with_name("mp4-check")
        if checker.is_file():
            checked = subprocess.run([str(checker), str(mp4), "--expect-tone", "440"], text=True,
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=10)
            assert checked.returncode == 0 and checked.stdout.rstrip().endswith("OK"), log[-1500:] + checked.stdout
        print(n.group(), len(data), "H.264 bytes matched")


if __name__ == "__main__":
    replay(Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / "tools/raw-recv/raw-view")
