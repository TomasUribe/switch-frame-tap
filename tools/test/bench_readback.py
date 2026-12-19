"""Compare two viewers on matching H.264 frames with dummy output.

Measure decode and hardware readback together. Both viewers need --frame-trace.
The input clip is encoded at 30 fps. The paced file reader feeds it roughly
every 16 ms, so this is a decoder experiment, not a real-time USB replay.
"""
import argparse
import csv
import json
import math
import os
from pathlib import Path
import re
import subprocess
import tempfile

from bench_codecs import CLIP, run
from pacing_replay import HEADER


def sample(folder, height, qp):
    raw = folder / "source.264"
    stream = folder / "source.sft"
    width = height * 16 // 9
    run("ffmpeg", "-nostdin", "-hide_banner", "-v", "error", "-filter_threads", "1", "-threads", "1",
        "-i", str(CLIP), "-vf", f"fps=30,scale={width}:{height}:flags=bicubic", "-an", "-pix_fmt", "yuv420p",
        "-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency", "-qp", str(qp), "-threads", "1",
        "-bf", "0", "-refs", "1", "-g", "240", "-x264-params", "aud=1:repeat-headers=1:scenecut=0",
        "-f", "h264", str(raw))
    data, _ = run("ffprobe", "-v", "error", "-show_entries", "packet=size,pos,flags", "-of", "json", str(raw))
    packets = json.loads(data)["packets"]
    if len(packets) != 200 or "K" not in packets[0]["flags"]:
        raise ValueError("unexpected test stream")
    with raw.open("rb") as src, stream.open("wb") as dst:
        for seq, p in enumerate(packets):
            size = int(p["size"])
            if int(p["pos"]) != src.tell() or size <= 0:
                raise ValueError("unexpected packet layout")
            flags = 6 if "K" in p["flags"] else 2
            dst.write(HEADER.pack(0x52544653, 2, flags, width, height, 30000, size, 0, seq))
            payload = src.read(size)
            if len(payload) != size:
                raise ValueError("incomplete source")
            dst.write(payload)
    return stream, round(raw.stat().st_size * 8 * 30 / len(packets) / 1e6, 3)


def measure(viewer, stream, index, software):
    folder = stream.parent
    trace = folder / f"frames-{index}.csv"
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software", SDL_AUDIODRIVER="dummy",
               **dict.fromkeys(("APPDATA", "LOCALAPPDATA", "XDG_DATA_HOME", "XDG_CONFIG_HOME",
                                "XDG_STATE_HOME"), str(folder)))
    proc = subprocess.run([str(viewer), "--file", str(stream), "--paced", "--software" if software else "--hwdec",
                           "--seconds", "4.6", "--frame-trace", str(trace)],
                          cwd=folder, env=env, capture_output=True, text=True, errors="replace", timeout=30)
    if proc.returncode:
        raise RuntimeError(proc.stderr[-500:])
    backend = re.findall(r"^decode: (d3d11va|software|vaapi|cuda|videotoolbox)$", proc.stderr, re.M)
    if not backend or len(set(backend)) != 1 or (backend[0] == "software") != software:
        raise RuntimeError("requested decoder unavailable or changed during replay")
    with trace.open(newline="") as f:
        values = {}
        last = -1
        for row in csv.DictReader(f):
            seq = int(row["seq"])
            if seq <= last:  # use the first pass once
                break
            last = seq
            values[seq] = int(row["ready_us"]) - int(row["decode_us"])
    return backend[0], values


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("before", type=Path)
    ap.add_argument("after", type=Path)
    ap.add_argument("--height", type=int, choices=[720, 1080], default=1080)
    ap.add_argument("--qp", type=int, choices=[20, 24, 28], default=20)
    ap.add_argument("--software-after", action="store_true")
    ap.add_argument("--pixel-test", type=Path, help="optional Windows nv12_pool_test executable")
    args = ap.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        path, rate = sample(Path(tmp), args.height, args.qp)
        if args.pixel_test:
            subprocess.run([str(args.pixel_test.resolve()), str(path)], check=True, timeout=60)
        order = [0, 1, 1, 0]
        viewers = [args.before.resolve(), args.after.resolve()]
        runs = [measure(viewers[k], path, i, k == 1 and args.software_after) for i, k in enumerate(order)]
        common = set(range(10, 200)).intersection(*(set(values) for _, values in runs))
        if len(common) < 150:
            raise RuntimeError("too few matching pictures")
        for i, (backend, values) in enumerate(runs):
            times = sorted(values[j] for j in common)
            print(json.dumps(dict(viewer="AB"[order[i]], height=args.height, qp=args.qp, rate_mbps=rate,
                                  backend=backend, shown=len(values), matched=len(times),
                                  p50_ms=times[(len(times)-1)//2]/1000,
                                  p95_ms=times[math.ceil(.95*len(times))-1]/1000, max_ms=times[-1]/1000)))


if __name__ == "__main__":
    main()
