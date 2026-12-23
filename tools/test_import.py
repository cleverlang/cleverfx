#!/usr/bin/env python3
"""`cleverfx import`: a .blend made here, imported, linted, and rendered as Cycles renders it."""
import json, os, re, shutil, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BLENDER = os.environ.get("BLENDER") or shutil.which("blender") or "/Applications/Blender.app/Contents/MacOS/Blender"
MAKE = r'''
import bpy, math, sys
import numpy as np
out = sys.argv[sys.argv.index("--") + 1]
bpy.ops.wm.read_factory_settings(use_empty=True)
s = bpy.context.scene
s.render.engine = "CYCLES"
s.render.resolution_x, s.render.resolution_y = 256, 160
s.view_settings.view_transform = "Standard"
c = s.cycles
c.samples, c.device, c.use_denoising, c.use_adaptive_sampling, c.sample_clamp_indirect = 512, "CPU", False, False, 0
W = s.world = bpy.data.worlds.new("w")
W.use_nodes = True
W.node_tree.nodes["Background"].inputs[0].default_value = (.2, .25, .3, 1)

def mat(name, build):
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    t = m.node_tree
    t.nodes.clear()
    n = lambda kind, **v: (lambda x: ([setattr(x.inputs[k], "default_value", y) for k, y in v.items()], x)[1])(t.nodes.new("ShaderNode" + kind))
    t.links.new(build(t, n).outputs[0], n("OutputMaterial").inputs[0])
    return m

def mixed(t, n, a, b, f):
    x = n("MixShader")
    x.inputs[0].default_value = f
    t.links.new(a.outputs[0], x.inputs[1])
    t.links.new(b.outputs[0], x.inputs[2])
    return x

def facing(t, n):
    a, b = n("BsdfAnisotropic", Color=(.7, .1, .05, 1), Roughness=.5), n("BsdfAnisotropic", Color=(.8, .8, .8, 1), Roughness=.2)
    a.distribution = "BECKMANN"
    x, w = mixed(t, n, a, b, .5), n("LayerWeight", Blend=.5)
    t.links.new(w.outputs["Facing"], x.inputs[0])
    return x

def portal(t, n):  # shines from its back
    x, g = mixed(t, n, n("BsdfTransparent"), n("Emission", Color=(1, .9, .7, 1), Strength=6.), .5), n("NewGeometry")
    t.links.new(g.outputs["Backfacing"], x.inputs[0])
    return x

def ball(name, x, m):
    bpy.ops.mesh.primitive_uv_sphere_add(segments=64, ring_count=32, radius=.7, location=(x, 0, .7))
    bpy.ops.object.shade_smooth()
    bpy.context.object.name = name
    bpy.context.object.data.materials.append(m)
bpy.ops.mesh.primitive_plane_add(size=30)
bpy.context.object.name = "Floor"
bpy.context.object.data.materials.append(mat("Floor", lambda t, n: n("BsdfDiffuse", Color=(.4, .4, .4, 1))))
ball("Paint", -1.6, mat("Paint", facing))
ball("Varnish", 0, mat("Varnish", lambda t, n: mixed(t, n, n("BsdfDiffuse", Color=(.1, .3, .6, 1)), n("BsdfAnisotropic", Color=(.8, .8, .8, 1), Roughness=.3), .1)))
ball("Pane", 1.6, mat("Pane", lambda t, n: mixed(t, n, n("BsdfGlass", Color=(1, 1, 1, 1), IOR=1.45), n("BsdfTransparent", Color=(.8, .8, .8, 1)), .8)))
bpy.ops.mesh.primitive_plane_add(size=2, location=(0, 1.5, 4))
o = bpy.context.object
o.name = "Portal"
o.visible_camera = o.visible_shadow = False
o.data.materials.append(mat("Portal", portal))
l = bpy.data.lights.new("Near", "POINT")
l.energy, l.shadow_soft_size = 40, .3
l.use_soft_falloff = True
l.cycles.max_bounces = 0
l.use_nodes = True
t = l.node_tree
e = next(n for n in t.nodes if n.type == "EMISSION")
f = t.nodes.new("ShaderNodeLightFalloff")
f.inputs["Strength"].default_value, f.inputs["Smooth"].default_value = 1, 1
t.links.new(f.outputs["Quadratic"], e.inputs["Strength"])
o = bpy.data.objects.new("Near", l)
o.location = (-2.6, -1.2, .5)
s.collection.objects.link(o)
k = bpy.data.objects.new("Camera", bpy.data.cameras.new("Camera"))
k.location, k.rotation_euler = (0, -7, 2.2), (math.radians(78), 0, 0)
s.collection.objects.link(k)
s.camera = k
bpy.ops.wm.save_as_mainfile(filepath=out + ".blend")
s.render.image_settings.file_format, s.render.image_settings.color_depth = "OPEN_EXR", "32"
s.render.filepath = out + ".exr"
bpy.ops.render.render(write_still=True)
i = bpy.data.images.load(out + ".exr")
np.array(i.pixels[:], "f4").reshape(160, 256, -1)[::-1, :, :3].astype("<f4").tofile(out + ".raw")
'''
FILM = r'''
import bpy, sys
import numpy as np
out = sys.argv[sys.argv.index("--") + 1]
bpy.ops.wm.read_factory_settings(use_empty=True)
s = bpy.context.scene
s.render.engine = "CYCLES"
s.render.resolution_x, s.render.resolution_y, s.frame_start, s.frame_end, s.render.fps = 256, 160, 1, 12, 24
s.view_settings.view_transform = "Standard"
c = s.cycles
c.samples, c.device, c.use_denoising, c.use_adaptive_sampling, c.sample_clamp_indirect = 512, "CPU", False, False, 0
W = s.world = bpy.data.worlds.new("w")
W.use_nodes = True
W.node_tree.nodes["Background"].inputs[0].default_value = (.5, .5, .5, 1)

def dress(name, col):
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    m.node_tree.nodes["Principled BSDF"].inputs["Base Color"].default_value = (*col, 1)
    o = bpy.context.object
    o.name = name
    o.data.materials.append(m)
    return o
bpy.ops.mesh.primitive_plane_add(size=30)
dress("Floor", (.4, .4, .4))
bpy.ops.mesh.primitive_cube_add(size=1, location=(-2, 0, .5))
o = dress("Mover", (.8, .1, .1))
o.keyframe_insert("location", frame=1)
o.keyframe_insert("rotation_euler", frame=1)
o.location, o.rotation_euler = (-1, 0, 1.2), (0, .5, 1)
o.keyframe_insert("location", frame=12)
o.keyframe_insert("rotation_euler", frame=12)
bpy.ops.mesh.primitive_ico_sphere_add(subdivisions=4, radius=.5, location=(.6, 0, .6))
bpy.ops.object.shade_smooth()
o = dress("Bender", (.2, .6, .2))
o.shape_key_add(name="Basis")
k = o.shape_key_add(name="tall")
for i, v in enumerate(o.data.vertices):
    k.data[i].co = (v.co.x * .6, v.co.y * .6, v.co.z * 2)
k.value = 0
k.keyframe_insert("value", frame=1)
k.value = 1
k.keyframe_insert("value", frame=12)
bpy.ops.mesh.primitive_uv_sphere_add(radius=.4, location=(2.2, 0, .9))
o = dress("Furry", (.3, .15, .1))
o.modifiers.new("fur", "PARTICLE_SYSTEM")
p = o.particle_systems[0].settings
p.type, p.count, p.hair_length, p.root_radius, p.tip_radius, p.radius_scale = "HAIR", 800, .25, 1, .5, .02
k = bpy.data.objects.new("Camera", bpy.data.cameras.new("Camera"))
k.location, k.rotation_euler = (0, -7, 1.6), (1.45, 0, 0)
s.collection.objects.link(k)
s.camera = k
k.keyframe_insert("location", frame=1)
k.location = (.6, -6.5, 1.8)
k.keyframe_insert("location", frame=12)
bpy.ops.wm.save_as_mainfile(filepath=out + ".blend")
s.render.image_settings.file_format, s.render.image_settings.color_depth = "OPEN_EXR", "32"
s.frame_set(12)
s.render.filepath = out + ".exr"
bpy.ops.render.render(write_still=True)
i = bpy.data.images.load(out + ".exr")
np.array(i.pixels[:], "f4").reshape(160, 256, -1)[::-1, :, :3].astype("<f4").tofile(out + ".raw")
'''
COMPARE = r'''
import sys, numpy as np
b = open(sys.argv[1], "rb").read().split(b"\n", 3)
w, h = map(int, b[1].split())
a = np.frombuffer(b[3], "<f4", w * h * 3).reshape(h, w, 3)
a = a[::-1] if float(b[2]) < 0 else a
r = np.fromfile(sys.argv[2], "<f4").reshape(h, w, 3)
q = lambda x: x.reshape(h // 16, 16, w // 16, 16, 3).mean((1, 3, 4))
d = np.abs(q(a) - q(r)) / q(r)
print(a.mean() / r.mean(), np.median(d), np.percentile(d, 90))
'''
failed = 0


def check(ok, what):
    global failed
    failed += not ok
    print("PASS" if ok else "FAIL", what, flush=True)


def fx(*a):
    return subprocess.run([ROOT / "cleverfx", *map(str, a)], capture_output=True, text=True)


def apart(ours, theirs):
    m = subprocess.run([BLENDER, "-b", "--factory-startup", "--python-exit-code", "1", "--python-expr", COMPARE.replace("sys.argv[1]", repr(str(ours))).replace("sys.argv[2]", repr(str(theirs)))], capture_output=True, text=True)
    return next([float(x) for x in l.split()] for l in m.stdout.splitlines() if re.fullmatch(r"[\d.e-]+ [\d.e-]+ [\d.e-]+", l))


if not Path(BLENDER).exists():
    sys.exit(print("SKIP: Blender is not installed"))
with tempfile.TemporaryDirectory() as work:
    work = Path(work).resolve()
    made = subprocess.run([BLENDER, "-b", "--factory-startup", "--python-exit-code", "1", "--python-expr", MAKE, "--", work / "s"], capture_output=True, text=True)
    if made.returncode:
        sys.exit(made.stdout[-2000:] + made.stderr[-2000:])
    run = fx("import", work / "s.blend", work / "scene")
    if run.returncode:
        sys.exit(run.stdout + run.stderr)
    told = json.loads(run.stdout)
    check(told["objects"] == 5 and told["lamps"] == 1, f"{told['objects']} objects and {told['lamps']} lamp arrive")
    text = (work / "scene/src/main.clvr").read_text()
    for what, pattern in (("a one-sided glowing mesh is a lamp", r"emit\(Emit\(.*oneside = true"), ("hidden from the camera and from shadows", r"val portal.*nocam = true, noshadow = true"),
                          ("a coat by viewing angle over Beckmann paint", r"beckmann = true.*coatFacing = 1"), ("glass mixed with nothing", r"clear = 0\.8"),
                          ("soft falloff, bounce limit and smoothing of a lamp", r"soft = true, reach = 0u32, smooth = 1")):
        check(re.search(pattern, text) is not None, what)
    again = fx("import", work / "s.blend", work / "scene")
    check(again.returncode != 0 and "--force" in again.stderr, "a scene that is there is not overwritten")
    lint = fx("lint", work / "scene")
    check(lint.returncode == 0, "the source lints" + ("" if lint.returncode == 0 else ": " + (lint.stdout + lint.stderr)[-600:]))
    shot = fx("render", work / "scene", "--frames", 1, "--w", 256, "--h", 160, "--spp", 1024, "--grade", "none", "--denoiser", "none", "--dump-linear", 0, work / "o.pfm", "--out", work / "o.png")
    if shot.returncode:
        sys.exit(shot.stdout + shot.stderr)
    mean, mid, far = apart(work / "o.pfm", work / "s.raw")
    check(abs(mean - 1) < .03 and mid < .03 and far < .12, f"as bright as Cycles: mean {mean:.3f}, 16-pixel blocks {mid:.1%} apart (median), {far:.1%} (90th percentile)")
    made = subprocess.run([BLENDER, "-b", "--factory-startup", "--python-exit-code", "1", "--python-expr", FILM, "--", work / "f"], capture_output=True, text=True)
    if made.returncode:
        sys.exit(made.stdout[-2000:] + made.stderr[-2000:])
    run = fx("import", work / "f.blend", work / "film", "--animate")
    if run.returncode:
        sys.exit(run.stdout + run.stderr)
    text = (work / "film/src/main.clvr").read_text()
    for what, pattern in (("an object's keyframes", r"play\((mover\w*), \1Keys, t\)"), ("the camera's path", r"lens = eye\[7u64\]"), ("a mesh that bends", r"cfxdeform\?deform=1"), ("particle hair", r"furryFur|FurryFur|furry\w*Fur|furry\w*Part")):
        check(re.search(pattern, text) is not None, what)
    lint = fx("lint", work / "film")
    check(lint.returncode == 0, "the film's source lints" + ("" if lint.returncode == 0 else ": " + (lint.stdout + lint.stderr)[-600:]))
    shot = fx("render", work / "film", "--frames", 12, "--fps", 24, "--w", 256, "--h", 160, "--spp", 512, "--grade", "none", "--denoiser", "none", "--dump-frame", 11, work / "p.png", "--dump-linear", 11, work / "p.pfm", "--out", work / "p.mp4")
    if shot.returncode:
        sys.exit(shot.stdout + shot.stderr)
    mean, mid, far = apart(work / "p.pfm", work / "f.raw")
    check(abs(mean - 1) < .03 and mid < .03 and far < .12, f"the last frame is as Cycles renders it: mean {mean:.3f}, blocks {mid:.1%} apart (median), {far:.1%} (90th percentile)")
sys.exit(1 if failed else 0)
