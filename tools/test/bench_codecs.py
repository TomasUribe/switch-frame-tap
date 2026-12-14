"""Compare picture sizes and distortion on a repository clip or test pattern, offline.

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


def options(codec, q, avc_high=False):
    if codec == "mjpeg":
        return ["-c:v", "mjpeg", "-strict", "unofficial", "-q:v", str(q)]
    intra = codec == "avc-intra"
    args = ["-preset", "ultrafast", "-tune", "zerolatency", "-g", "1" if intra else "240",
            "-bf", "0", "-refs", "1", "-qp", str(q)]
    if codec == "hevc":
        return ["-c:v", "libx265", *args, "-x265-params", "pools=none:frame-threads=1:scenecut=0:log-level=error"]
    extra = ":cabac=1:8x8dct=1" if avc_high else ""
    return ["-c:v", "libx264", *args, "-x264-params", "scenecut=0:rc-lookahead=0" + extra]


def measure(reference, path, fps, codec, q, avc_high=False):
    ff = ["ffmpeg", "-nostdin", "-hide_banner", "-filter_threads", "1", "-threads", "1"]
    run(*ff, "-v", "error", "-y", "-i", str(reference), "-an", *options(codec, q, avc_high), "-threads:v", "1",
        "-pix_fmt", "yuv420p", "-color_range", "tv", str(path))
    if avc_high and codec.startswith("avc") and q:
        _, headers = run(*ff, "-i", str(path), "-c", "copy", "-bsf:v", "trace_headers",
                         "-frames:v", "1", "-f", "null", "-")
        for field, value in (("profile_idc", 100), ("entropy_coding_mode_flag", 1), ("transform_8x8_mode_flag", 1)):
            if not re.search(rf"\b{field}\s+[01]+ = {value}\s*$", headers, re.M):
                raise RuntimeError(f"Missing AVC High parameter {field}={value}")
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
    ap.add_argument("--source", choices=("clip", "clip1080", "pattern1080"), default="clip",
                    help="original clip, bicubic enlargement or generated 1920x1080 motion chart")
    ap.add_argument("--avc-high", action="store_true",
                    help="enable and verify H.264 CABAC and 8x8 transform support (needs trace_headers)")
    args = ap.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp)
        reference = path / "reference.y4m"
        src = ["-i", str(CLIP)]
        vf = f"fps={args.fps}"
        if args.source == "clip1080":
            vf += ",scale=1920:1080:flags=bicubic"
        elif args.source == "pattern1080":
            src = ["-f", "lavfi", "-i", "testsrc2=size=1920x1080:rate=60"]
        run("ffmpeg", "-v", "error", "-nostdin", "-threads", "1", *src, "-an",
            "-filter_threads", "1", "-vf", vf, "-frames:v", str(round(400 * args.fps / 60)),
            "-pix_fmt", "yuv420p", str(reference))
        if args.source != "clip":
            with reference.open("rb") as f:
                if b" W1920 H1080 " not in f.readline():
                    raise RuntimeError("Unexpected test resolution")
        # Matroska timestamps are rounded to milliseconds. A lossless
        # control must match every source frame, including at 60 fps.
        control = measure(reference, path / "control.mkv", args.fps, "avc", 0)
        if control["ssim"] != 1 or control["ssim_y"] != 1:
            raise RuntimeError(f"Reference comparison failed: {control}")
        for codec in ("avc", "hevc", "avc-intra", "mjpeg"):
            for q in ((2, 4, 7, 10) if codec == "mjpeg" else (16, 20, 24, 28)):
                result = measure(reference, path / "encoded.mkv", args.fps, codec, q, args.avc_high)
                result.update(source=args.source, avc_high=args.avc_high and codec.startswith("avc"))
                print(json.dumps(result), flush=True)


if __name__ == "__main__":
    main()
