"""Compare picture sizes and distortion on the same repository clip, offline.

These are software encoders on the host. Neither their speed nor their quality
is a proxy for the firmware on a physical Switch. Never uploads a recording.
"""
import argparse
import json
import math
from pathlib import Path
import re
import subprocess
import tempfile

CLIP = Path(__file__).resolve().parents[2] / "docs/stream-mk8-title-60fps.mp4"


def run(*cmd):
    proc = subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=180)
    if proc.returncode:
        raise RuntimeError(proc.stderr[-1500:])
    return proc.stdout, proc.stderr


def options(codec, q):
    if codec == "mjpeg":
        return ["-c:v", "mjpeg", "-strict", "unofficial", "-q:v", str(q)]
    intra = codec == "avc-intra"
    args = ["-preset", "ultrafast", "-tune", "zerolatency", "-g", "1" if intra else "240",
            "-bf", "0", "-refs", "1", "-qp", str(q)]
    if codec == "hevc":
        return ["-c:v", "libx265", *args, "-x265-params", "pools=none:frame-threads=1:scenecut=0:log-level=error"]
    return ["-c:v", "libx264", *args, "-x264-params", "scenecut=0:rc-lookahead=0"]


def measure(reference, path, fps, codec, q):
    ff = ["ffmpeg", "-nostdin", "-hide_banner", "-filter_threads", "1", "-threads", "1"]
    run(*ff, "-v", "error", "-y", "-i", str(reference), "-an", *options(codec, q), "-threads:v", "1",
        "-pix_fmt", "yuv420p", "-color_range", "tv", str(path))
    _, log = run(*ff, "-i", str(path), "-threads", "1", "-i", str(reference), "-filter_complex_threads", "1",
                 "-filter_complex", f"[0:v]scale=in_range=tv:out_range=tv,format=yuv420p,settb=1/{fps},setpts=N[v];"
                 f"[1:v]settb=1/{fps},setpts=N[r];[v][r]ssim", "-an", "-f", "null", "-")
    score = re.search(r"SSIM Y:([0-9.]+).*?All:([0-9.]+)", log)
    if not score:
        raise RuntimeError("FFmpeg did not report SSIM")
    raw, _ = run("ffprobe", "-v", "error", "-show_entries", "packet=size,flags", "-of", "json", str(path))
    packets = json.loads(raw)["packets"]
    lengths = sorted(int(p["size"]) for p in packets)
    if len(lengths) != round(400 * fps / 60):
        raise RuntimeError("Frame count changed")
    return dict(codec=codec, q=q, frames=len(lengths), fps=fps, keys=sum("K" in p["flags"] for p in packets),
                Mbps=round(sum(lengths) * 8 * fps / len(lengths) / 1e6, 3),
                p50_bytes=lengths[(len(lengths) - 1) // 2], p95_bytes=lengths[math.ceil(.95*len(lengths))-1],
                max_bytes=max(lengths), ssim_y=float(score[1]), ssim=float(score[2]))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--fps", type=int, choices=[30, 60], default=30)
    args = ap.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp)
        reference = path / "reference.y4m"
        run("ffmpeg", "-v", "error", "-nostdin", "-threads", "1", "-i", str(CLIP), "-an",
            "-filter_threads", "1", "-vf", f"fps={args.fps}", "-pix_fmt", "yuv420p", str(reference))
        # Matroska timestamps are rounded to milliseconds. A lossless
        # control must match every source frame, including at 60 fps.
        control = measure(reference, path / "control.mkv", args.fps, "avc", 0)
        if control["ssim"] != 1 or control["ssim_y"] != 1:
            raise RuntimeError(f"Reference comparison failed: {control}")
        for codec in ("avc", "hevc", "avc-intra", "mjpeg"):
            for q in ((2, 4, 7, 10) if codec == "mjpeg" else (16, 20, 24, 28)):
                print(json.dumps(measure(reference, path / "encoded.mkv", args.fps, codec, q)), flush=True)


if __name__ == "__main__":
    main()
