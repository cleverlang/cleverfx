"""Check finished CleverFX images and video with nine numerical invariants."""

import argparse
from collections import Counter
import json
import math
from pathlib import Path
import struct
import subprocess
import sys


# Rec.709 luma on display RGB. Thresholds apply to every sampled frame.
BLACK_MAX = CLIP_MAX = 95.0  # percent of pixels
RANGE_MIN = 0.08
MEAN_MIN, MEAN_MAX = 0.04, 0.85
EDGE_MIN = 0.008
CHANNEL_MAX = 70.0  # percent with one channel clipped and both others near zero
JUMP_MAX = 0.20
SAMPLE_W, SAMPLE_H = 160, 90


class InvalidPixels(ValueError):
    pass


def ppm_frames(source):
    """Read concatenated P6 frames, checking every sample including high-bit-depth PPM."""
    def token():
        word = bytearray()
        while byte := source.read(1):
            if byte == b"#":
                source.readline()
            elif not byte.isspace():
                word.extend(byte)
                break
        while byte := source.read(1):
            if byte.isspace():
                break
            word.extend(byte)
        return bytes(word)

    while magic := token():
        if magic != b"P6":
            raise InvalidPixels("expected binary P6 pixels")
        try:
            width, height, maximum = int(token()), int(token()), int(token())
        except ValueError as error:
            raise InvalidPixels("bad PPM header") from error
        if not (0 < width and 0 < height and 0 < maximum <= 65535):
            raise InvalidPixels("invalid PPM dimensions or sample range")
        size = width * height * 3 * (1 if maximum < 256 else 2)
        if size > 150_000_000:
            raise InvalidPixels("PPM frame is too large")
        rgb = source.read(size)
        if len(rgb) != size:
            raise InvalidPixels("truncated PPM pixels")
        if maximum > 255:
            rgb = [sample for (sample,) in struct.iter_unpack(">H", rgb)]
        if maximum != 255:
            if max(rgb) > maximum:
                raise InvalidPixels("PPM sample exceeds the declared range")
            rgb = bytes(round(sample * 255 / maximum) for sample in rgb)
        yield width, height, rgb


def edge_energy(luma, width, height):
    if width < 3 or height < 3:
        return 0.0
    total = 0.0
    for y in range(1, height - 1):
        top, mid, bot = (y - 1) * width, y * width, (y + 1) * width
        for x in range(1, width - 1):
            a, b, c = luma[top + x - 1:top + x + 2]
            d, _, f = luma[mid + x - 1:mid + x + 2]
            g, h, i = luma[bot + x - 1:bot + x + 2]
            total += math.hypot(c + 2 * f + i - a - 2 * d - g, g + 2 * h + i - a - 2 * b - c)
    return total / ((width - 2) * (height - 2) * 4 * 255)


def metrics(width, height, rgb):
    # Integer Rec.709 weights sum to 10,000. Keep precision for exposure and clipping.
    luma = []
    crushed = 0
    for r, g, b in zip(rgb[::3], rgb[1::3], rgb[2::3]):
        luma.append(2126 * r + 7152 * g + 722 * b)
        if max(r, g, b) >= 253 and r + g + b - max(r, g, b) <= 26:
            crushed += 1
    size = len(luma)
    scale = 2550000
    histogram = Counter(luma)

    def quantile(q):
        index = int((size - 1) * q)
        for value, count in sorted(histogram.items()):
            index -= count
            if index < 0:
                return value / scale

    return {
        "luma": sum(luma) / (size * scale),
        "p05": quantile(0.05),
        "p95": quantile(0.95),
        "black_pct": 100 * sum(n for k, n in histogram.items() if k < scale * 0.01) / size,
        "clip_pct": 100 * sum(n for k, n in histogram.items() if k > scale * 0.99) / size,
        "edge": edge_energy([v / 10000 for v in luma], width, height),
        "channel_pct": 100 * crushed / size,
    }


def frames_from(path):
    if path.suffix.lower() == ".ppm":
        with path.open("rb") as src:
            for w, h, rgb in ppm_frames(src):
                step = max(1, math.ceil(max(w / SAMPLE_W, h / SAMPLE_H)))
                if step == 1:
                    yield w, h, rgb
                else:
                    pixels = bytearray()
                    for y in range(0, h, step):
                        row = rgb[y * w * 3:(y + 1) * w * 3]
                        pixels.extend(v for triplet in zip(row[::3 * step], row[1::3 * step], row[2::3 * step])
                                      for v in triplet)
                    yield math.ceil(w / step), math.ceil(h / step), pixels
        return
    # Decode all frames at their original cadence. Downsample for predictable oracle cost.
    command = ["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
               "-i", str(path), "-map", "0:v:0", "-an", "-sn", "-dn",
               "-vf", "scale='min(160,iw)':'min(90,ih)':force_original_aspect_ratio=decrease:flags=area",
               "-fps_mode", "passthrough", "-threads", "1", "-c:v", "ppm", "-f", "image2pipe", "pipe:1"]
    with subprocess.Popen(command, stdout=subprocess.PIPE) as decoder:
        try:
            yield from ppm_frames(decoder.stdout)
        finally:
            decoder.stdout.close()
            if decoder.wait():
                raise InvalidPixels("ffmpeg could not decode all frames")


def evaluate(path):
    issues = set()
    totals = Counter()
    previous = None
    count = 0
    try:
        if path.is_file() and path.stat().st_size > 0:
            for width, height, rgb in frames_from(path):
                m = metrics(width, height, rgb)
                count += 1
                for key, value in m.items():
                    totals[key] += value
                if m["black_pct"] >= BLACK_MAX:
                    issues.add("not_black")
                if m["clip_pct"] >= CLIP_MAX:
                    issues.add("not_blown_out")
                if m["p95"] - m["p05"] < RANGE_MIN:
                    issues.add("dynamic_range")
                if not MEAN_MIN <= m["luma"] <= MEAN_MAX:
                    issues.add("mean_luminance")
                if m["edge"] < EDGE_MIN:
                    issues.add("edge_energy")
                if m["channel_pct"] >= CHANNEL_MAX:
                    issues.add("color_sanity")
                if previous is not None and abs(m["luma"] - previous) > JUMP_MAX:
                    issues.add("temporal_stability")
                previous = m["luma"]
    except (OSError, InvalidPixels) as error:
        print(f"cleverfx oracle: {error}", file=sys.stderr)
        issues.add("no_nan_inf")
    if not count:
        issues.add("non_empty")
    keys = ("luma", "p05", "p95", "black_pct", "clip_pct", "edge")
    values = {k: round(totals[k] / count, 3) if count else None for k in keys}
    return {"ok": not issues, **values, "issues": sorted(issues)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--strict", action="store_true", help="exit 1 if any invariant fails")
    args = parser.parse_args()
    result = evaluate(args.output.resolve())
    print(json.dumps(result, separators=(",", ":"), allow_nan=False))
    return int(args.strict and not result["ok"])


if __name__ == "__main__":
    sys.exit(main())
