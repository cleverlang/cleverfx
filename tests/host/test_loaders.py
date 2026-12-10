#!/usr/bin/env python3
"""CGEO0001 / CFXT0001 / CFXV0001 host loaders: round trips against independent code.

  1. files from tools/gen_test_takes.py (the writer whose files the C runtime plays) and
     Python struct writers (CFXV per the v3 contract, 32-byte poses, part-relative indices,
     a part-less mesh) are read by `cleverfx-cli probe` and compared with a struct reader;
  2. files from the CleverLang writers (`cleverfx-cli gen`) are parsed with struct and
     compared with what the generator is defined to write, then probed again;
  3. truncated and corrupted files must be refused with a message and exit status 1:
     never a trap (a signal) and never a wrong answer.

  python3 tests/host/test_loaders.py [--bench]
"""
import json
import math
import os
import random
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from common import ROOT, close, diff, run_cli, timed

checks = 0


def check(cond, what):
    global checks
    checks += 1
    if not cond:
        raise AssertionError(what)


def probe(path, *args):
    done = run_cli("probe", path, *args)
    check(done.returncode == 0, f"probe {path}: exit {done.returncode}: {done.stderr.decode()[:300]}")
    return json.loads(done.stdout)


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def align16(n):
    return (n + 15) & ~15


# ---- struct readers (written from clever-world SPEC sections 1-2 and the v3 contract) ----------

def read_cgeo(data):
    magic, version, flags, nv, nt, nm, np_, nb, _ = struct.unpack_from("<8s8I", data, 0)
    assert magic == b"CGEO0001" and version == 1
    lo, hi = struct.unpack_from("<3f", data, 40), struct.unpack_from("<3f", data, 52)
    verts_at = 64
    tris_at = align16(verts_at + nv * 32)
    meshlets_at = align16(tris_at + nt * 12)
    parts_at = align16(meshlets_at + nm * 48)
    verts = [struct.unpack_from("<8f", data, verts_at + i * 32) for i in range(nv)]
    tris = [struct.unpack_from("<3I", data, tris_at + i * 12) for i in range(nt)]
    parts = [struct.unpack_from("<4I4f3ff3fI", data, parts_at + i * 64) for i in range(np_)]
    return {"flags": flags, "verts": verts, "tris": tris, "parts": parts, "lo": lo, "hi": hi, "meshlets": nm, "bonds": nb}


def expect_cgeo(data, relative=False):
    g = read_cgeo(data)
    # no part table: one part centred on the header bounds with unit mass (the renderer's rule)
    mid = [0.5 * (a + b) for a, b in zip(g["lo"], g["hi"])]
    parts = g["parts"] or [(0, len(g["verts"]), 0, len(g["tris"]), *mid, 1.0, 0, 0, 0, 0, 0, 0, 0, 0)]
    table = []
    for p in parts:
        vo, vc, to, tc = p[:4]
        total = sum(sum(g["tris"][to + t]) + (3 * vo if relative else 0) for t in range(tc))
        table.append({"vert_offset": vo, "vert_count": vc, "tri_offset": to, "tri_count": tc, "material": p[15],
                      "mass": p[7], "volume": p[11], "com": list(p[4:7]), "global_index_sum": total})
    pos = [v[:3] for v in g["verts"]]
    return {"format": "cgeo", "flags": g["flags"], "vertices": len(g["verts"]), "triangles": len(g["tris"]),
            "meshlets": g["meshlets"], "parts": len(parts), "file_parts": len(g["parts"]), "bonds": g["bonds"],
            "relative_indices": relative, "aabb_min": list(g["lo"]), "aabb_max": list(g["hi"]),
            "min": [min(p[k] for p in pos) for k in range(3)], "max": [max(p[k] for p in pos) for k in range(3)],
            "position_sum": math.fsum(x for p in pos for x in p),
            "normal_uv_sum": math.fsum(x for v in g["verts"] for x in v[3:]), "part_table": table}


def read_take(data):
    magic, version, flags, n, nf, fps_num, fps_den, stride, _, index = struct.unpack_from("<8s8IQ", data, 0)
    assert magic == b"CFXT0001" and version == 1
    bodies = [struct.unpack_from("<4I3fI", data, 64 + i * 32) for i in range(n)]
    first = 64 + n * 32

    def pose(f, i):
        base = (struct.unpack_from("<Q", data, index + f * 8)[0] if index else first + f * n * stride) + i * stride
        if stride == 48:
            v = struct.unpack_from("<3f4f3ffI", data, base)
            return {"p": list(v[0:3]), "q": list(v[3:7]), "v": list(v[7:10]), "scale": v[10], "flags": v[11]}
        v = struct.unpack_from("<3f4fI", data, base)
        return {"p": list(v[0:3]), "q": list(v[3:7]), "v": [0.0, 0.0, 0.0], "scale": 1.0, "flags": v[7]}

    return {"flags": flags, "n": n, "nf": nf, "fps": (fps_num, fps_den), "stride": stride, "index": index,
            "bodies": bodies, "pose": pose}


def expect_take(data, seconds_frame):
    t = read_take(data)
    frames = []
    for f in (0, t["nf"] // 2, t["nf"] - 1):
        poses = [t["pose"](f, i) for i in range(t["n"])]
        frames.append({"frame": f, "sum": math.fsum(x for p in poses for x in (*p["p"], *p["q"], *p["v"], p["scale"])),
                       "flag_sum": sum(p["flags"] for p in poses), "last_body": poses[-1]})
    return {"format": "cfxtake", "flags": t["flags"], "bodies": t["n"], "frames": t["nf"], "fps_num": t["fps"][0],
            "fps_den": t["fps"][1], "pose_stride": t["stride"], "indexed": t["index"] != 0,
            "body_table": [{"body_id": b[0], "mesh_id": b[1], "material_id": b[2], "flags": b[3],
                            "half_extents": list(b[4:7]), "color": b[7]} for b in t["bodies"][:4]],
            "frame_checks": frames, "sample_t": seconds_frame * t["fps"][1] / t["fps"][0],
            "sample": t["pose"](seconds_frame, 0)}


def half(x):
    return struct.unpack("<e", struct.pack("<e", x))[0]


def write_cfxv(nx, ny, nz, nf, fps, lo, hi, temperature, z_up, rng):
    flags = 1 | (2 if temperature else 0) | (4 if z_up else 0)
    out = bytearray(struct.pack("<8s8I6f", b"CFXV0001", 1, flags, nx, ny, nz, nf, fps, 1, *lo, *hi))
    frames = []
    for _ in range(nf):
        grid = []
        for _ in range(nx * ny * nz):
            d = half(rng.choice([0.0, 0.0, rng.uniform(0.0, 4.0)]))
            t = half(rng.uniform(280.0, 1200.0))
            out += struct.pack("<e", d) + (struct.pack("<e", t) if temperature else b"")
            grid.append((d, t))
        frames.append(grid)
    return bytes(out), frames


def trilinear(grid, nx, ny, nz, p):
    def at(x, y, z):
        return grid[x + nx * (y + ny * z)][0]
    g = [min(max(p[k] * n - 0.5, 0.0), n - 1.0) for k, n in enumerate((nx, ny, nz))]
    i = [min(int(math.floor(v)), n - 2) if n > 1 else 0 for v, n in zip(g, (nx, ny, nz))]
    f = [v - a for v, a in zip(g, i)]
    j = [min(a + 1, n - 1) for a, n in zip(i, (nx, ny, nz))]
    acc = 0.0
    for dz, wz in ((i[2], 1 - f[2]), (j[2], f[2])):
        for dy, wy in ((i[1], 1 - f[1]), (j[1], f[1])):
            for dx, wx in ((i[0], 1 - f[0]), (j[0], f[0])):
                acc += at(dx, dy, dz) * wx * wy * wz
    return acc


def expect_cfxv(data, frames, dims, fps, lo, hi, temperature, z_up):
    nx, ny, nz = dims
    out = []
    for f in (0, len(frames) - 1):
        grid = frames[f]
        dens = [d for d, _ in grid]
        out.append({"frame": f, "density_sum": math.fsum(dens), "temperature_sum": math.fsum(t for _, t in grid) if temperature else 0.0,
                    "max_density": max(dens), "mean_density": f32(math.fsum(dens) / len(dens)),
                    "occupied": sum(d > 0 for d in dens), "negative": sum(d < 0 for d in dens),
                    "corner": grid[(nx - 1) + nx * (0 + ny * (nz - 1))][0]})
    return {"format": "cfxvol", "flags": 1 | (2 if temperature else 0) | (4 if z_up else 0), "nx": nx, "ny": ny, "nz": nz,
            "frames": len(frames), "fps_num": fps, "fps_den": 1, "voxel_bytes": 4 if temperature else 2, "z_up": z_up,
            "aabb_min": [f32(x) for x in lo], "aabb_max": [f32(x) for x in hi], "frame_checks": out}


def same(want, got, name, tol=1e-5, skip=()):
    got = {k: v for k, v in got.items() if k not in skip}
    for frame in got.get("frame_checks", []):
        for k in skip:
            frame.pop(k, None)
    d = diff(want, got, tol=tol)
    check(not d, f"{name}: " + "; ".join(d[:6]))


def corrupt(path, data, work, name, rng, expect_reject_all=False):
    """Truncations and field damage: an error or a consistent read, never a signal."""
    rejected = accepted = 0
    cuts = sorted(set([0, 1, 7, 8, 12, 31, 32, 63, 64, 65, 96, len(data) // 2, len(data) - 17, len(data) - 1]
                      + [rng.randrange(len(data)) for _ in range(24)]))
    cases = [(f"cut{c}", data[:c]) for c in cuts if 0 <= c < len(data)]
    for field in range(8, 64, 4):  # every header word: huge, zero, off by one
        for value in (0xFFFFFFFF, 0, None, 0x7FFFFFF0):
            b = bytearray(data)
            old = struct.unpack_from("<I", b, field)[0]
            struct.pack_into("<I", b, field, (old + 1) & 0xFFFFFFFF if value is None else value)
            if bytes(b) != data:
                cases.append((f"field{field}={value}", bytes(b)))
    for k in range(40):
        b = bytearray(data)
        at = rng.randrange(len(b))
        b[at] ^= 1 << rng.randrange(8)
        cases.append((f"flip{k}", bytes(b)))
    target = work / f"bad_{name}{path.suffix}"
    for label, blob in cases:
        target.write_bytes(blob)
        done = run_cli("probe", target, timeout=60)
        check(done.returncode in (0, 1), f"{name} {label}: exit {done.returncode} (a trap?) {done.stderr.decode()[:200]}")
        if done.returncode == 1:
            check(done.stderr.strip(), f"{name} {label}: refused without a message")
            rejected += 1
        else:
            json.loads(done.stdout)
            accepted += 1
        if label.startswith("cut"):
            check(done.returncode == 1, f"{name} {label}: a truncated file was accepted")
    return rejected, accepted


def main():
    bench = "--bench" in sys.argv
    rng = random.Random(11)
    with tempfile.TemporaryDirectory(dir=os.path.realpath(ROOT / "out")) as tmp:
        work = Path(tmp)
        # 1a. the repository's own Python writer
        subprocess.run([sys.executable, ROOT / "tools/gen_test_takes.py", "--out", work, "--rocks", "40", "--dominoes", "400"],
                       check=True, stdout=subprocess.DEVNULL)
        cgeo = (work / "boulders_test.cgeo").read_bytes()
        same(expect_cgeo(cgeo), probe(work / "boulders_test.cgeo"), "boulders_test.cgeo")
        print(f"ok   cgeo  boulders_test.cgeo ({len(cgeo)} bytes, 126 parts) matches the struct reader")
        for name in ("rockfall_test.cfxtake", "domino_test_10k.cfxtake"):
            data = (work / name).read_bytes()
            t = read_take(data)
            for frame in (0, t["nf"] // 3, t["nf"] - 1):
                want = expect_take(data, frame)
                got = probe(work / name, "--t", repr(want["sample_t"]))
                same(want, got, f"{name} frame {frame}", tol=2e-5)
            # between two frames: position lerp, and the result stays a unit quaternion
            mid = probe(work / name, "--t", repr((1.5) * t["fps"][1] / t["fps"][0]))["sample"]
            a, b = t["pose"](1, 0), t["pose"](2, 0)
            check(all(abs(mid["p"][k] - 0.5 * (a["p"][k] + b["p"][k])) < 1e-5 for k in range(3)), f"{name}: lerp {mid}")
            check(abs(math.sqrt(sum(x * x for x in mid["q"])) - 1.0) < 1e-5, f"{name}: nlerp {mid}")
            print(f"ok   take  {name} ({t['n']} bodies, {t['nf']} frames, indexed) matches the struct reader")

        # 1b. layouts the Python tool does not write
        take = bytearray(struct.pack("<8s8IQ16x", b"CFXT0001", 1, 0, 3, 4, 24, 1, 32, 0, 0))
        for i in range(3):
            take += struct.pack("<4I3fI", i, 0, 0, 0, 1.0, 2.0, 3.0, 0xFF8040FF)
        for f in range(4):
            for i in range(3):
                take += struct.pack("<3f4fI", i + f * 0.5, f * 0.25, -1.0 * i, 0.0, 0.0, 0.0, 1.0, 1 + (f & 1) * 2)
        (work / "pose32.cfxtake").write_bytes(take)
        for frame in (0, 2, 3):
            want = expect_take(bytes(take), frame)
            same(want, probe(work / "pose32.cfxtake", "--t", repr(want["sample_t"])), f"pose32 frame {frame}")
        print("ok   take  32-byte poses without velocities, contiguous frames (scale 1, flags at +28)")

        verts = [(x * 1.0, y * 1.0, 0.0, 0.0, 0.0, 1.0, x / 2, y / 2) for y in range(2) for x in range(3)]
        verts += [(5.0 + x, y * 1.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0) for y in range(2) for x in range(2)]
        local = [[(0, 1, 4), (0, 4, 3), (1, 2, 5), (1, 5, 4)], [(0, 1, 3), (0, 3, 2)]]
        for relative, parted in ((True, True), (False, False)):
            tris = [t if relative or pi == 0 else tuple(i + 6 for i in t) for pi, part in enumerate(local) for t in part]
            parts = [(0, 6, 0, 4, 1.0, 0.5, 0.0, 3.0, 1, 1, 1, 0.5, 0, 0, 0, 2), (6, 4, 4, 2, 5.5, 0.5, 1.0, 1.5, 1, 1, 1, 0.25, 5, 0, 1, 9)]
            blob = bytearray(struct.pack("<8s8I6f", b"CGEO0001", 1, 8, len(verts), len(tris), 0, 2 if parted else 0, 0, 0,
                                         0, 0, 0, 6, 1, 1))
            blob += b"".join(struct.pack("<8f", *v) for v in verts)
            blob += b"\0" * (align16(len(blob)) - len(blob))
            blob += b"".join(struct.pack("<3I", *t) for t in tris)
            blob += b"\0" * (align16(len(blob)) - len(blob))
            if parted:
                blob += b"".join(struct.pack("<4I4f3ff3fI", *p) for p in parts)
            name = f"{'relative' if relative else 'partless'}.cgeo"
            (work / name).write_bytes(blob)
            same(expect_cgeo(bytes(blob), relative), probe(work / name), name)
        print("ok   cgeo  part-relative indices detected; a part-less file reads as one part")

        for dims, temperature, z_up in (((6, 4, 5), True, True), ((3, 3, 3), False, False), ((1, 1, 1), True, False), ((16, 8, 4), False, True)):
            lo, hi = (-1.0, 0.0, -2.5), (2.0, 1.5, 3.25)
            data, frames = write_cfxv(*dims, 3, 24, lo, hi, temperature, z_up, rng)
            path = work / f"vol_{dims[0]}_{int(temperature)}.cfxvol"
            path.write_bytes(data)
            got = probe(path)
            for check_frame, f in zip(got["frame_checks"], (0, 2)):
                sample = check_frame.pop("center_sample")
                check(abs(sample - trilinear(frames[f], *dims, (0.5, 0.5, 0.5))) < 1e-4, f"cfxvol sample {sample}")
            same(expect_cfxv(data, frames, dims, 24, lo, hi, temperature, z_up), got, path.name, tol=1e-6)
        print("ok   cfxv  four grids from a contract-table struct writer: header, f16 voxels, x + nx*(y + ny*z), trilinear sample")

        # 2. the CleverLang writers, read back by struct
        for kind, ext in (("cgeo", ".cgeo"), ("cfxtake", ".cfxtake"), ("cfxvol", ".cfxvol")):
            path = work / f"written{ext}"
            done = run_cli("gen", kind, path)
            check(done.returncode == 0, done.stderr.decode())
            data = path.read_bytes()
            got = probe(path)
            if kind == "cgeo":
                g = read_cgeo(data)
                check(len(g["verts"]) == 16 and len(g["tris"]) == 16 and len(g["parts"]) == 2 and g["flags"] == 8, g["parts"])
                check(g["verts"][5] == (0.5, 0.25, 0.125, 0.0, 0.0, 1.0, f32(1 / 3), 0.5) and g["tris"][0] == (0, 1, 5)
                      and g["tris"][15] == (13, 15, 14) and g["parts"][1][:4] == (12, 4, 12, 4) and g["parts"][1][15] == 3
                      and g["parts"][0][7] == 2.5, "cgeo writer content")
                check(list(g["lo"]) == [0.0, 0.0, -1.5] and list(g["hi"]) == [3.0, 1.0, 0.75], (g["lo"], g["hi"]))
                check(len(data) == align16(align16(align16(64 + 16 * 32) + 16 * 12)) + 2 * 64 and len(data) % 16 == 0, len(data))
                same(expect_cgeo(data), got, "written.cgeo")
            elif kind == "cfxtake":
                t = read_take(data)
                check((t["n"], t["nf"], t["fps"], t["stride"], t["flags"]) == (5, 7, (30, 1), 48, 1) and t["index"] % 8 == 0
                      and t["index"] >= 64 + 5 * 32, t)
                for f in range(7):
                    off = struct.unpack_from("<Q", data, t["index"] + f * 8)[0]
                    check(off % 16 == 0 and off == struct.unpack_from("<Q", data, t["index"])[0] + f * 5 * 48, off)
                    for i in range(5):
                        p = t["pose"](f, i)
                        a = f32(f32(0.1) * f) + f32(f32(0.3) * i)
                        check(p["p"] == [i + 0.5 * f, 0.25 * f, 2.0 - 0.125 * (f * i)] and p["scale"] == 1.0 + 0.5 * i
                              and p["flags"] == (3 if (f + i) % 3 == 0 else 1) and p["v"] == [0.5, -0.25 * i, -float(f)]
                              and abs(p["q"][2] - math.sin(f32(a) * 0.5)) < 1e-6 and abs(p["q"][3] - math.cos(f32(a) * 0.5)) < 1e-6, (f, i, p))
                check(len(data) == struct.unpack_from("<Q", data, t["index"])[0] + 7 * 5 * 48, len(data))
                check(t["bodies"][4] == (104, 0, 7, 4, 4.5, 0.25, 0.5, 0x10203044), t["bodies"][4])
                same(expect_take(data, 3), probe(path, "--t", "0.1"), "written.cfxtake")
            else:
                head = struct.unpack_from("<8s8I6f", data, 0)
                check(head[:9] == (b"CFXV0001", 1, 7, 6, 4, 5, 3, 24, 1) and head[9:] == (-1.0, 0.0, -2.0, 2.0, 1.5, 3.0), head)
                check(len(data) == 64 + 3 * 6 * 4 * 5 * 4, len(data))
                frames = []
                for f in range(3):
                    grid = []
                    for z in range(5):
                        for y in range(4):
                            for x in range(6):
                                d, t = struct.unpack_from("<2e", data, 64 + (f * 120 + x + 6 * (y + 4 * z)) * 4)
                                check(d == (0.0 if (x + y + z) % 4 == 0 else (x + 2 * y + 3 * z + f) * 0.0625)
                                      and t == half(300.0 + x * y + f * 0.5), (f, x, y, z, d, t))
                                grid.append((d, t))
                    frames.append(grid)
                for fc in got["frame_checks"]:
                    fc.pop("center_sample")
                same(expect_cfxv(data, frames, (6, 4, 5), 24, (-1.0, 0.0, -2.0), (2.0, 1.5, 3.0), True, True), got, "written.cfxvol", tol=1e-6)
            print(f"ok   {kind:<7} written by the CleverLang writer, parsed by struct ({len(data)} bytes), read back")

        # 3. damage
        for name in ("written.cgeo", "written.cfxtake", "written.cfxvol", "pose32.cfxtake", "relative.cgeo"):
            path = work / name
            rejected, accepted = corrupt(path, path.read_bytes(), work, name.replace(".", "_"), rng)
            print(f"ok   bad   {name}: {rejected} damaged files refused with a message, {accepted} read consistently, 0 traps")
        done = run_cli("probe", work / "missing.cgeo")
        check(done.returncode == 1 and b"cannot read" in done.stderr, done.stderr)

        if bench:
            subprocess.run([sys.executable, ROOT / "tools/gen_test_takes.py", "--out", work / "big"], check=True, stdout=subprocess.DEVNULL)
            for name in ("boulders_test.cgeo", "rockfall_test.cfxtake", "domino_test_10k.cfxtake"):
                path = work / "big" / name
                best = min(timed(lambda: run_cli("probe", path))[1] for _ in range(5))
                print(f"bench probe {name} ({path.stat().st_size / 1e6:.1f} MB, mapped): {best:.1f} ms whole process")
    print(f"PASS: {checks} checks")


if __name__ == "__main__":
    main()
