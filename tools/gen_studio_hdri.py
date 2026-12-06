#!/usr/bin/env python3
"""Generate two linear-light Radiance panoramas without third-party packages."""

import argparse
from math import cos, exp, frexp, pi, sin
from pathlib import Path


def wrap(angle):
    return (angle + pi) % (2 * pi) - pi


def box(azimuth, elevation, center, tilt, width, height):
    x = abs(wrap(azimuth - center))
    y = abs(elevation - tilt)
    # A one-texel penumbra holds the rectangular outline under downsampling.
    return max(0, min(1, (width - x) * 180)) * max(0, min(1, (height - y) * 180))


def studio(azimuth, elevation):
    key = 52 * box(azimuth, elevation, -1.8, 0.48, 0.31, 0.52)
    fill = 19 * box(azimuth, elevation, 0.17, 0.33, 0.26, 0.36)
    strip = 36 * box(azimuth, elevation, 2.44, 0.64, 0.08, 0.42)
    base = 0.018 + 0.045 * exp(-3 * abs(elevation + 0.3))
    return (base + key + fill * 0.69 + strip,
            base + key * 0.93 + fill * 0.82 + strip * 0.8,
            base + key * 0.82 + fill + strip * 0.61)


def sunset(azimuth, elevation):
    sun_azimuth, sun_elevation = 1.11, 0.085
    angle = wrap(azimuth - sun_azimuth)
    radius2 = (angle * cos(sun_elevation)) ** 2 + (elevation - sun_elevation) ** 2
    solar = 980 * exp(-radius2 / 0.000055) if elevation > 0 else 0
    near_sun = exp(-radius2 * 4.5)
    horizon = exp(-abs(elevation) * 6.0)
    sky = max(0, sin(elevation))
    ground = exp(min(0, elevation) * 4)
    ambient = 0.045 * ground
    return (ambient + 1.1 * horizon * (0.34 + near_sun) + solar,
            ambient + 0.36 * horizon * (0.62 + near_sun) + 0.19 * sky + solar * 0.58,
            ambient + 0.29 * horizon + 0.64 * sky + solar * 0.21)


def rgbe(rgb):
    peak = max(rgb)
    if peak < 1e-32:
        return (0, 0, 0, 0)
    mantissa, power = frexp(peak)
    scale = 256 * mantissa / peak
    return (*[min(255, int(value * scale)) for value in rgb], power + 128)


def write_channel(output, channel):
    literal = bytearray()
    x = 0
    while x < len(channel):
        run = 1
        while run < 127 and x + run < len(channel) and channel[x + run] == channel[x]:
            run += 1
        if run >= 4:
            if literal:
                output.write(bytes((len(literal),)) + literal)
                literal.clear()
            output.write(bytes((128 + run, channel[x])))
            x += run
        else:
            literal.append(channel[x])
            if len(literal) == 128:
                output.write(bytes((len(literal),)) + literal)
                literal.clear()
            x += 1
    if literal:
        output.write(bytes((len(literal),)) + literal)


def panorama(path, width, height, lighting):
    with path.open("wb") as output:
        output.write(f"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y {height} +X {width}\n".encode("ascii"))
        for y in range(height):
            elevation = pi * (0.5 - (y + 0.5) / height)
            row = [rgbe(lighting(2 * pi * ((x + 0.5) / width - 0.5), elevation)) for x in range(width)]
            output.write(bytes((2, 2, width >> 8, width & 255)))
            for channel in zip(*row):
                write_channel(output, channel)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=Path(__file__).resolve().parents[1] / "assets" / "hdri")
    parser.add_argument("--width", type=int, default=512, help="2:1 panorama width, 8–4096")
    args = parser.parse_args()
    if not 8 <= args.width <= 4096 or args.width % 2:
        parser.error("--width must be an even number between 8 and 4096")
    args.out.mkdir(parents=True, exist_ok=True)
    for name, lighting in (("studio", studio), ("sunset", sunset)):
        panorama(args.out / f"{name}.hdr", args.width, args.width // 2, lighting)


if __name__ == "__main__":
    main()
