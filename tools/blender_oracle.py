"""Independent glTF oracle: Blender's own importer evaluates a rigged .glb at a given time.

Run inside Blender:
  Blender -b --factory-startup --python tools/blender_oracle.py -- rig.glb CLIP TIME out.json

Writes {"validator": {...counts...}, "verts": [[x, y, z], ...]} with vertices of the evaluated
(armature + shape keys) mesh in Blender world space, which uses the same Z-up mapping as CleverFX
((x, y, z)_glTF -> (x, -z, y)). Vertex order follows the importer, which keeps glTF order for a
single-primitive mesh; multi-primitive meshes are concatenated in primitive order.
"""

import json
import sys

import bpy

argv = sys.argv[sys.argv.index("--") + 1:]
path, clip, time, out = argv[0], argv[1], float(argv[2]), argv[3]

bpy.ops.wm.read_factory_settings(use_empty=True)
bpy.ops.import_scene.gltf(filepath=path)
scene = bpy.context.scene
fps = scene.render.fps / scene.render.fps_base

armatures = [o for o in scene.objects if o.type == "ARMATURE"]
meshes = [o for o in scene.objects if o.type == "MESH"]
actions = list(bpy.data.actions)
report = {"armatures": len(armatures), "bones": sum(len(a.data.bones) for a in armatures), "meshes": len(meshes),
          "shape_keys": sorted({k.name for m in meshes if m.data.shape_keys for k in m.data.shape_keys.key_blocks}),
          "actions": sorted(a.name for a in actions), "vertices": sum(len(m.data.vertices) for m in meshes)}

# Activate the requested clip on every animated datablock (Blender's importer names actions
# "<clip>_<object>" or "<clip>" depending on version; match by prefix).
for obj in list(scene.objects) + [m.data.shape_keys for m in meshes if m.data.shape_keys]:
    ad = obj.animation_data
    if not ad:
        continue
    match = [a for a in actions if a.name == clip or a.name.startswith(clip + "_") or a.name.startswith(clip)]
    for track in list(ad.nla_tracks):
        ad.nla_tracks.remove(track)
    for a in match:
        try:
            ad.action = a
            if hasattr(ad, "action_slot") and a.slots:
                for slot in a.slots:
                    try:
                        ad.action_slot = slot
                        break
                    except Exception:
                        continue
            break
        except Exception:
            continue

frame = time * fps
scene.frame_set(int(frame), subframe=frame - int(frame))
deps = bpy.context.evaluated_depsgraph_get()
verts, rest = [], []
# Only skinned meshes (the importer can add helper meshes, e.g. bone display shapes).
for m in [m for m in meshes if any(mod.type == "ARMATURE" for mod in m.modifiers)]:
    ev = m.evaluated_get(deps)
    mesh = ev.to_mesh()
    mw = m.matrix_world
    verts += [list(mw @ v.co) for v in mesh.vertices]
    ev.to_mesh_clear()
    rest += [list(v.co) for v in m.data.vertices]   # bind pose, glTF POSITION in Blender (Z-up) axes
with open(out, "w") as f:
    json.dump({"validator": report, "verts": verts, "rest": rest}, f)
print("ORACLE", json.dumps(report))
