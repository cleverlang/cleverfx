#!/usr/bin/env python3
"""Image statistics without numpy: mean luma and an isolated-firefly count (via ffmpeg gray8)."""

import subprocess
import sys


def gray(path):
    probe = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
                            "stream=width,height", "-of", "csv=p=0", str(path)], capture_output=True, text=True, check=True)
    w, h = (int(x) for x in probe.stdout.strip().split(",")[:2])
    raw = subprocess.run(["ffmpeg", "-v", "error", "-i", str(path), "-f", "rawvideo", "-pix_fmt", "gray", "-"],
                         capture_output=True, check=True).stdout
    return w, h, raw


def image_stats(path):
    """mean_luma in [0, 1]; fireflies = bright pixels (>= 160) at least 2x all four neighbors."""
    w, h, g = gray(path)
    fireflies = 0
    for y in range(1, h - 1):
        row = y * w
        for x in range(1, w - 1):
            v = g[row + x]
            if v >= 160:
                half = v >> 1
                if g[row + x - 1] <= half and g[row + x + 1] <= half and g[row - w + x] <= half and g[row + w + x] <= half:
                    fireflies += 1
    return {"mean_luma": round(sum(g) / (255.0 * len(g)), 5), "fireflies": fireflies}


if __name__ == "__main__":
    for p in sys.argv[1:]:
        print(p, image_stats(p))
