#!/usr/bin/env python3
"""Verify generated OBJs independently and load each with CleverFX's C OBJ loader."""

import argparse
import math
import os
from collections import defaultdict
from pathlib import Path
import shlex
import subprocess
import tempfile


# Expected boundary edges and connected components.
EXPECTED = {
    "flume": (0, 1),
    "vase": (0, 1),
    "wave": (480, 1),
    "splash": (0, 1),
    "logo": (0, 8),
    "sculpture": (0, 1),
}

CREASED = {"logo"}

LOADER_CHECK = r"""
#include "mesh_loader.h"

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    PenMesh mesh = {0};
    if (!pen_load_obj(argv[1], &mesh)) return 3;
    int ok = mesh.nVerts == strtoul(argv[2], NULL, 10)
          && mesh.nTris == strtoul(argv[3], NULL, 10);
    for (uint32_t i = 0; i < mesh.nVerts && ok; ++i) {
        size_t k = (size_t)i * 3;
        double x = mesh.nrm[k], y = mesh.nrm[k + 1], z = mesh.nrm[k + 2];
        ok = fabs(x * x + y * y + z * z - 1.0) < 0.00002
          && isfinite(mesh.uv[(size_t)i * 2]) && isfinite(mesh.uv[(size_t)i * 2 + 1]);
    }
    pen_mesh_free(&mesh);
    return ok ? 0 : 4;
}
"""


def require(ok, context):
    if not ok:
        raise ValueError(context)


def sub(a, b):
    return tuple(x - y for x, y in zip(a, b))


def cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
            a[0] * b[1] - a[1] * b[0])


def verify_obj(path, expectation):
    channels = {"v": [], "vt": [], "vn": []}
    faces = []
    for number, line in enumerate(path.read_text().splitlines(), 1):
        fields = line.split("#", 1)[0].split()
        if not fields:
            continue
        token, *values = fields
        location = f"{path.name}:{number}"
        if token in channels:
            vector = tuple(map(float, values))
            require(len(vector) == (2 if token == "vt" else 3), f"{location}: vector arity")
            require(all(map(math.isfinite, vector)), f"{location}: NaN or infinity")
            if token == "vn":
                require(abs(math.hypot(*vector) - 1) < 2e-6, f"{location}: non-unit normal")
            channels[token].append(vector)
        elif token == "f":
            require(len(values) == 3, f"{location}: expected triangle")
            face = []
            for value in values:
                indices = tuple(map(int, value.split("/")))
                require(len(indices) == 3, f"{location}: expected v/vt/vn")
                for index, array in zip(indices, channels.values()):
                    require(1 <= index <= len(array), f"{location}: bad face index")
                require(len(set(indices)) == 1, f"{location}: mismatched TriMesh attributes")
                face.append(indices[0] - 1)
            faces.append(tuple(face))
        else:
            raise ValueError(f"{location}: unexpected OBJ record {token!r}")

    vertices = channels["v"]
    require(vertices and faces, f"{path.name}: empty mesh")
    require(all(len(values) == len(vertices) for values in channels.values()), path.name)
    if path.stem in CREASED:  # its edges carry two normals: one vertex a side
        first = {}
        at = [first.setdefault(p, len(first)) for p in vertices]
        faces = [tuple(at[i] for i in face) for face in faces]
        vertices, counts = list(first), (len(vertices), len(faces))
    else:
        counts = len(vertices), len(faces)
    edges = defaultdict(list)
    links = [defaultdict(set) for _ in vertices]
    neighbors = [set() for _ in vertices]
    face_keys = set()
    volume6 = 0
    for i, (a, b, c) in enumerate(faces):
        face_key = tuple(sorted((a, b, c)))
        require(face_key not in face_keys, f"{path.name}: duplicate triangle {i}")
        face_keys.add(face_key)
        p, q, r = vertices[a], vertices[b], vertices[c]
        require(math.hypot(*cross(sub(q, p), sub(r, p))) > 0, f"{path.name}: zero-area triangle {i}")
        volume6 += sum(x * y for x, y in zip(p, cross(q, r)))
        for start, end, other in ((a, b, c), (b, c, a), (c, a, b)):
            edges[tuple(sorted((start, end)))].append(start < end)
            links[start][end].add(other)
            links[start][other].add(end)
            neighbors[start].add(end)
            neighbors[end].add(start)

    boundary = sum(len(uses) == 1 for uses in edges.values())
    nonmanifold = sum(len(uses) > 2 for uses in edges.values())
    winding = sum(len(uses) == 2 and uses[0] == uses[1] for uses in edges.values())
    require(nonmanifold == winding == 0, f"{path.name}: {nonmanifold} nonmanifold, {winding} winding errors")
    for vertex, link in enumerate(links):
        require(link, f"{path.name}: unused vertex {vertex}")
        fan = visit(link, next(iter(link)))
        endpoints = sum(len(adjacent) == 1 for adjacent in link.values())
        require(len(fan) == len(link) and endpoints in (0, 2) and
                all(len(adjacent) in (1, 2) for adjacent in link.values()),
                f"{path.name}: non-manifold vertex fan at {vertex}")

    visited = set()
    components = 0
    for vertex in range(len(vertices)):
        if vertex not in visited:
            visited.update(visit(neighbors, vertex))
            components += 1
    if expectation:
        require((boundary, components) == expectation,
                f"{path.name}: got {(boundary, components)}, expected {expectation} boundary edges/components")
    if boundary == 0:
        require(volume6 > 0, f"{path.name}: closed surface has inward winding or no volume")

    low = tuple(min(axis) for axis in zip(*vertices))
    high = tuple(max(axis) for axis in zip(*vertices))
    bounds = " to ".join(str(tuple(round(value, 5) for value in end)) for end in (low, high))
    print(f"{path.name}: {len(vertices):,} vertices, {len(faces):,} triangles, bounds {bounds}, "
          f"{boundary} boundary edges, {components} components, NaN/Inf=0, "
          f"nonmanifold=0, winding errors=0")
    return counts


def visit(graph, start):
    visited = {start}
    pending = [start]
    while pending:
        for item in graph[pending.pop()]:
            if item not in visited:
                visited.add(item)
                pending.append(item)
    return visited


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, nargs="?", default=Path("out/geo_selftest"))
    args = parser.parse_args()
    paths = sorted(args.directory.glob("*.obj"))
    missing = set(EXPECTED) - {path.stem for path in paths}
    require(not missing, f"missing generated OBJ files: {', '.join(sorted(missing))}")
    runtime = Path(__file__).resolve().parents[2] / "runtime"
    with tempfile.TemporaryDirectory(prefix="cleverfx-obj-check-") as temp:
        loader = Path(temp) / "check-obj"
        subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-x", "c", "-std=c11",
                        "-D_POSIX_C_SOURCE=200809L", "-O2", "-I", str(runtime),
                        "-o", str(loader), "-", "-lm"], input=LOADER_CHECK, text=True, check=True)
        for path in paths:
            nv, nt = verify_obj(path, EXPECTED.get(path.stem))
            subprocess.run([str(loader), str(path), str(nv), str(nt)], check=True)
    print(f"Runtime OBJ loader accepted all {len(paths)} meshes.")


if __name__ == "__main__":
    main()
