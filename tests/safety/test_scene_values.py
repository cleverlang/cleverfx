#!/usr/bin/env python3
"""Numbers in a scene that no exporter writes: an error or a picture, never a dead renderer."""
from common import *


def show(lines, **env):
    with scratch() as t:
        (Path(t) / "m.obj").write_text("v 0 0 0\nv 1 0 0\nv 0 0 1\nf 1 2 3\n"); e = Live(**env); r = e.load(t, HEAD + "sphere c 0 0 1 r 1 mat m1\n" + lines)
        if r["ok"]: r = e.ask(op="render", out=str(Path(t) / "o.png"), w=64, h=64, spp=1, denoise=False)
        e.load(t, BALL); e.err.seek(0); r["log"] = e.err.read().decode(errors="replace"); e.close()
        return r


NUMBERS = ("-1", "-0.5", "nan", "inf", "-inf", "1e30", "4294967296", "18446744073709551616")


def test_whole_numbers_that_are_none():
    dead = []
    lines = [f"bounces {k} %s\n" for k in ("diffuse", "glossy", "transmission", "total", "clamp", "rr", "direct")]
    lines += ["material m2 plastic col 1 1 1 pattern %s\nsphere c 0 0 0 r 1 mat m2\n", "mesh path m.obj pos 0 0 0 rot 0 0 0 scale 1 1 1 mat m1 reach %s\n",
              "overlay text text abc typeon %s\n", "dustpuff pos 0 0 1 radius 1 time -1 density 1\ndustpuffs res 16 freq %s\n", "dustpuff pos 0 0 1 radius 1 time -1 density %s\ndustpuffs res 16\n",
              "dustpuff pos %s 0 1 radius 1 time -1 density 1\ndustpuffs res 16\n", "dustpuff pos 0 0 1 radius %s time -1 density 1\ndustpuffs res 16\n"]
    for line in lines:
        for n in NUMBERS:
            try: show(line % n)
            except Dead as d: dead.append((line % n).strip().split("\n")[-1]); print("        stopped by:", repr(line % n))
    assert not dead, f"{len(dead)} scenes"


main(globals())
