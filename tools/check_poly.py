"""Compares the polygon modeller (src/modeling/poly.clvr) with Blender's modifiers, point by point.

blender -b --factory-startup -P tools/check_poly.py -- CAGES
CAGES is what the test program prints: `mesh NAME`, `v x y z`, `f i j k ..`, `c a b sharpness`. NAME.LEVELS is
our subdivision of NAME, NAME.mirror, NAME.array and NAME.solidify the same as those modifiers.
"""
import sys

import bpy
from mathutils import Vector
from mathutils.kdtree import KDTree

meshes, now = {}, None
for line in open(sys.argv[sys.argv.index("--") + 1]):
    k, *w = line.split()
    if k == "mesh":
        now = meshes[w[0]] = {"v": [], "f": [], "c": {}}
    elif k == "v":
        now["v"].append(tuple(map(float, w)))
    elif k == "f":
        now["f"].append(tuple(map(int, w)))
    elif k == "c":
        now["c"][frozenset(map(int, w[:2]))] = float(w[2])
bad = 0
for name, ours in meshes.items():
    base, _, levels = name.rpartition(".")
    if not base:
        continue
    cage = meshes[base]
    used = sorted({i for f in cage["f"] for i in f})
    new = {i: k for k, i in enumerate(used)}
    m = bpy.data.meshes.new(name)
    m.from_pydata([cage["v"][i] for i in used], [], [[new[i] for i in f] for f in cage["f"]])
    assert not m.validate(verbose=True), name
    weight = m.attributes.new("crease_edge", "FLOAT", "EDGE")
    for e in m.edges:
        weight.data[e.index].value = (cage["c"].get(frozenset(used[i] for i in e.vertices), 0) / 10) ** .5
    o = bpy.data.objects.new(name, m)
    bpy.context.scene.collection.objects.link(o)
    if levels == "mirror":
        s = o.modifiers.new("s", "MIRROR")
        s.merge_threshold = 1e-4
    elif levels == "array":
        s = o.modifiers.new("s", "ARRAY")
        s.count, s.use_relative_offset, s.use_constant_offset = 3, False, True
        s.constant_offset_displace = (0, 1.5, .25)
    elif levels == "solidify":
        s = o.modifiers.new("s", "SOLIDIFY")
        s.thickness, s.offset, s.use_even_offset = .2, -1, True
    else:
        s = o.modifiers.new("s", "SUBSURF")
        s.levels, s.quality = int(levels), 6
    theirs = o.evaluated_get(bpy.context.evaluated_depsgraph_get()).to_mesh()
    mine = sorted({i for f in ours["f"] for i in f})
    tree = KDTree(len(mine))
    for i in mine:
        tree.insert(ours["v"][i], i)
    tree.balance()
    worst = max((tree.find(v.co)[2], tuple(v.co)) for v in theirs.vertices)
    ok = len(theirs.vertices) == len(mine) and len(theirs.polygons) == len(ours["f"]) and worst[0] < 1e-4
    bad += not ok
    print("PASS" if ok else "FAIL", f"{name}: {len(mine)} points (Blender {len(theirs.vertices)}), {len(ours['f'])} faces (Blender {len(theirs.polygons)}), farthest apart {worst[0]:.2e} m at {[round(x, 3) for x in worst[1]]}")
print("Blender", bpy.app.version_string)
sys.stdout.flush()
if bad:
    raise SystemExit(1)
