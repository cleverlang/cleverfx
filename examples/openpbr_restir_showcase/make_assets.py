#!/usr/bin/env python3
"""Assets and benchmark scenes for examples/openpbr_restir_showcase (written to ./assets).

ceiling_N.obj   a ceiling of N small emissive triangles (N/2 squares on a jittered, gently
                waved grid, facing down) for the many-light benchmarks.
bench_*.cfx     the benchmark scenes BENCH_RESTIR_OPENPBR.md measures:
  bench_ceiling_N.cfx         slate floor, brass sphere, white box under ceiling_N (one bounce)
  bench_ceiling_N_direct.cfx  the same, direct light only (what ReSTIR DI resamples)
  bench_brass_ceiling.cfx     an isotropic brass sphere alone under ceiling_4096 (glossy reflections)
  caustic_*.cfx               the caustic light-tracing checks
bench/ holds the measuring scripts (Blender's Python, for OpenImageIO): cmp.py (mean, PSNR, relRMSE),
tiles.py (per-tile mean error), dpsnr.py (display-space PSNR), crops.py (the hero's caustic crops) and
bench.py (min and median ms/frame over repeated runs).
"""
import math
import os
import random

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "assets")


def ceiling(path, tris, extent=6.0, size=0.035, z=3.0):
    quads = tris // 2
    side = int(math.ceil(math.sqrt(quads)))
    rnd = random.Random(7)
    verts, faces = [], []
    k = 0
    for j in range(side):
        for i in range(side):
            if k >= quads:
                break
            x = -extent + 2 * extent * (i + 0.5 + 0.3 * (rnd.random() - 0.5)) / side
            y = -extent + 2 * extent * (j + 0.5 + 0.3 * (rnd.random() - 0.5)) / side
            zz = z + 0.4 * math.sin(0.7 * x) * math.cos(0.5 * y)
            b = len(verts) + 1
            verts += [(x - size, y - size, zz), (x + size, y - size, zz), (x + size, y + size, zz), (x - size, y + size, zz)]
            faces += [(b, b + 2, b + 1), (b, b + 3, b + 2)]
            k += 1
    with open(path, "w") as o:
        for p in verts:
            o.write("v %.5f %.5f %.5f\n" % p)
        for f in faces:
            o.write("f %d %d %d\n" % f)


HEADER = """camera pos 0 -7.5 1.6 target 0 0 1 lens 26
sky zenith 0 0 0 nadir 0 0 0
"""
OBJECTS = """material floor plastic col 0.5 0.5 0.5 rough 0.45
material brass metal col 0.95 0.74 0.42 rough 0.3 aniso 0.6
material white plastic col 0.8 0.8 0.8 rough 0.6
material glow emit emit 1.6 1.4 1.1
box lo -8 -8 -0.1 hi 8 8 0 mat floor
sphere c -1.2 0 0.7 r 0.7 mat brass
box lo 0.7 -0.2 0 hi 1.9 1 1.2 mat white
"""
ONE_BOUNCE = "bounces diffuse 1 glossy 1 transmission 1 total 1 clamp 0\n"
DIRECT = "bounces diffuse 0 glossy 0 transmission 0 total 0 clamp 0\n"


def write(name, text):
    with open(os.path.join(OUT, name), "w") as o:
        o.write(text)


def main():
    os.makedirs(OUT, exist_ok=True)
    for n in (256, 4096, 65536):
        size = 0.0175 if n == 65536 else 0.035 * math.sqrt(65536 / n) * 0.5
        ceiling(os.path.join(OUT, "ceiling_%d.obj" % n), n, size=size)
        mesh = 'mesh path "ceiling_%d.obj" mat glow nosmooth\n' % n
        write("bench_ceiling_%d.cfx" % n, HEADER + ONE_BOUNCE + OBJECTS + mesh)
        write("bench_ceiling_%d_direct.cfx" % n, HEADER + DIRECT + OBJECTS + mesh)
    write("bench_brass_ceiling.cfx", """camera pos 0 -4 1.2 target 0 0 0.7 lens 35
sky zenith 0 0 0 nadir 0 0 0
""" + DIRECT + """material brass metal col 0.95 0.74 0.42 rough 0.3
material glow emit emit 1.6 1.4 1.1
sphere c 0 0 0.7 r 0.7 mat brass
mesh path "ceiling_4096.obj" mat glow nosmooth
""")
    # Caustic light-tracing checks (BENCH_RESTIR_OPENPBR.md section 3). caustic_norm: plain direct light,
    # for CFX_CAUSTIC_TEST=1 against NEE; caustic_ball(_disp): a glass sphere's caustic against
    # high-spp --caustics path.
    norm = """camera pos 0 -5 2.2 target 0 0 0.4 lens 35
sky zenith 0 0 0 nadir 0 0 0
bounces diffuse 0 glossy 0 transmission 0 total 0 clamp 0
material floor plastic col 0.5 0.45 0.4 rough 0.5
material white clay col 0.8 0.8 0.8 rough 0.9
material glow emit emit 6 5.5 5
box lo -6 -6 -0.1 hi 6 6 0 mat floor
box lo -0.5 -0.5 0 hi 0.5 0.5 0.8 mat white
rect c -1.2 -0.6 2.0 u 0 0.3 0 v 0.4 0 0 mat glow light rad 6 5.5 5 nocam oneside caustics
"""
    write("caustic_norm.cfx", norm)
    write("caustic_norm_dof.cfx", norm.replace("lens 35", "lens 35 fstop 2.8 focus 0 0 0.4"))
    ball = """camera pos 0 -4.2 2.4 target 0 0.2 0.3 lens 35
sky zenith 0 0 0 nadir 0 0 0
bounces diffuse 2 glossy 4 transmission 8 total 10 clamp 0
material floor plastic col 0.6 0.58 0.55 rough 0.6
material glass glass col 1 1 1 ior 1.5
material glow emit emit 40 38 35
box lo -6 -6 -0.1 hi 6 6 0 mat floor
sphere c 0 0.3 0.5 r 0.5 mat glass
rect c -0.8 1.4 2.6 u 0 0.15 0 v 0.15 0 0 mat glow light rad 40 38 35 nocam oneside caustics
"""
    write("caustic_ball.cfx", ball)
    write("caustic_ball_disp.cfx", ball.replace("ior 1.5", "ior 1.6 abbe 25"))
    print("wrote", OUT)


if __name__ == "__main__":
    main()
