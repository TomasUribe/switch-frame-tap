#!/usr/bin/env python3
"""Dynamic resolution (Super Mario Galaxy docked): the game draws 1488x1056 of
its 1920x1080 picture, the rest is an older one. The viewer must stretch that
part over the whole 16:9 picture as the Switch's screen does - no bars at the
sides, nothing of the old picture at the edges. No screen needed (SDL dummy)."""
import os, struct, subprocess, sys, tempfile
from fractions import Fraction
from pathlib import Path
import av
import numpy as np

VIEW = Path(__file__).resolve().parent / "raw-view"
W, H, CW, CH = 1920, 1080, 1488, 1056


def frames(n):
    enc = av.CodecContext.create("libx264", "w")
    enc.width, enc.height, enc.pix_fmt = W, H, "yuv420p"
    enc.time_base = Fraction(1, 60)
    enc.options = {"preset": "ultrafast", "tune": "zerolatency", "g": "1", "crf": "20"}
    img = np.zeros((H, W, 3), np.uint8)
    img[:] = (255, 0, 255)            # the old picture: magenta
    img[:CH, :CW] = (0, 200, 0)       # what the game drew: green
    out = []
    for i in range(n):
        f = av.VideoFrame.from_ndarray(img, format="rgb24")
        f.pts = i
        out += [bytes(p) for p in enc.encode(f)]
    return out


def main():
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        with open(td / "s.sft", "wb") as f:
            for i, p in enumerate(frames(240)):     # H.264 | key | crop
                f.write(struct.pack("<IHHIIIIII", 0x52544653, 2, 2 | 4 | 32, W, H, 0, len(p), CW << 16 | CH, i) + p)
        env = dict(os.environ, HOME=str(td), XDG_CONFIG_HOME=str(td / "c"), XDG_STATE_HOME=str(td / "st"), SDL_VIDEODRIVER="dummy",
                   SDL_RENDER_DRIVER="software", SDL_AUDIODRIVER="dummy")   # the CI machine has no GPU either
        r = subprocess.run([str(VIEW), "--file", str(td / "s.sft"), "--paced", "--software", "--upscaler", "off", "--window", "1280x720",
                            "--seconds", "3", "--shot", str(td / "shot.bmp")], env=env, capture_output=True, text=True, timeout=60)
        assert (td / "shot.bmp").exists(), r.stderr[-1500:]
        px = av.open(str(td / "shot.bmp")).decode(video=0).__next__().to_ndarray(format="rgb24").astype(int)
        h, w = px.shape[:2]
        assert (w, h) == (1280, 720), (w, h)
        green = (px[..., 1] > 150) & (px[..., 0] < 60) & (px[..., 2] < 60)
        ui = np.zeros((h, w), bool); ui[:80, -120:] = True      # the Settings button may be there
        ui[600:700, 400:880] = True                             # and a message
        bad = ~green & ~ui
        ys, xs = np.nonzero(bad)
        assert not bad.any(), f"{bad.sum()} pixels are not the game's picture: x {xs.min()}-{xs.max()}, y {ys.min()}-{ys.max()}, e.g. {px[ys[0], xs[0]]}"
    print("crop_test OK")


if __name__ == "__main__":
    sys.exit(main())
