"""Renders what `{"op":"dump","out":PREFIX}` of the live renderer wrote with Blender Cycles: same geometry,
camera, lights, sky, bounces and clamp, with the closest Principled materials (no procedural patterns).

blender -b --factory-startup -P tools/race_cycles.py -- PREFIX OUT METAL|OPTIX|CUDA HDRI|- WxH:SPP:REPS[:SEED] ...
"""
import json
import sys
from pathlib import Path
from time import perf_counter

import bpy
import numpy as np
from mathutils import Matrix, Vector

src, prefix, backend, hdri, *jobs = sys.argv[sys.argv.index("--") + 1:]
S = json.loads(Path(src + ".json").read_text())
raw = Path(src + ".bin").read_bytes()
V = np.dtype([("p", "<f4", 3), ("n", "<f4", 3), ("uv", "<f4", 2), ("t", "<f4", 4)])
verts = np.frombuffer(raw, V, int(S["vertices"]))
tris = np.frombuffer(raw, np.dtype([("i", "<u4", 3), ("s", "<u4")]), int(S["triangles"]), verts.nbytes)
bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene


def material(m, col):
    out = bpy.data.materials.new("m")
    out.use_nodes = True
    tree = out.node_tree
    tree.nodes.clear()
    kind, rgba = int(m["kind"]), (*[a * b for a, b in zip(m["col"], col)], 1.0)
    if kind == 0:
        n = tree.nodes.new("ShaderNodeBsdfDiffuse")
    elif kind == 2:
        n = tree.nodes.new("ShaderNodeBsdfGlass")
        n.inputs["Roughness"].default_value, n.inputs["IOR"].default_value = m["rough"], m["ior"]
    elif kind in (4, 5):
        n = tree.nodes.new("ShaderNodeEmission")
        rgba = (*m["aux"], 1.0)
        n.inputs["Strength"].default_value = 1.0
    else:
        n = tree.nodes.new("ShaderNodeBsdfPrincipled")
        n.distribution = "GGX"
        n.inputs["Metallic"].default_value = 1.0 if kind == 1 else m["metallic"] if kind == 7 else 0.0
        n.inputs["Roughness"].default_value = m["rough"]
    n.inputs[0].default_value = rgba
    if kind == 11:
        tree.nodes.clear()
        n = tree.nodes.new("ShaderNodeBsdfHairPrincipled")
        n.model, n.parametrization = "CHIANG", "COLOR"
        for name, x in {"Color": rgba, "Roughness": m["rough"], "Radial Roughness": m["coat"], "Coat": 0.0, "IOR": m["ior"],
                        "Offset": m["bump"], "Random Roughness": 0.0}.items():
            n.inputs[name].default_value = x
    if kind == 8:  # leafEval of shading.clvr: diffuse on both sides under a Schlick cuticle
        tree.nodes.clear()
        new, link = tree.nodes.new, tree.links.new
        back = [min(max(a * c * m["coat"], 0), 1 - c) for a, c in zip(m["aux"], rgba)]
        front, through, body = new("ShaderNodeBsdfDiffuse"), new("ShaderNodeBsdfTranslucent"), new("ShaderNodeAddShader")
        front.inputs[0].default_value, through.inputs[0].default_value = rgba, (*back, 1.0)
        link(front.outputs[0], body.inputs[0])
        link(through.outputs[0], body.inputs[1])
        wax, under, face = new("ShaderNodeBsdfMetallic"), new("ShaderNodeMixShader"), new("ShaderNodeLayerWeight")
        face.inputs["Blend"].default_value = 0.5  # facing = 1 - cos
        power, mix = new("ShaderNodeMath"), new("ShaderNodeMath")
        power.operation, mix.operation = "POWER", "MULTIPLY_ADD"
        f0 = ((m["ior"] - 1) / (m["ior"] + 1)) ** 2
        wax.distribution, wax.fresnel_type = "GGX", "F82"  # a white edge tint is Schlick's curve at the half vector
        wax.inputs["Base Color"].default_value, wax.inputs["Edge Tint"].default_value = (f0, f0, f0, 1), (1, 1, 1, 1)
        wax.inputs["Roughness"].default_value = m["rough"]
        power.inputs[1].default_value, mix.inputs[1].default_value, mix.inputs[2].default_value = 5, 1 - f0, f0
        link(face.outputs["Facing"], power.inputs[0])
        link(power.outputs[0], mix.inputs[0])
        link(mix.outputs[0], under.inputs[0])
        link(body.outputs[0], under.inputs[1])
        n = new("ShaderNodeAddShader")
        link(under.outputs[0], n.inputs[0])
        link(wax.outputs[0], n.inputs[1])
    tree.links.new(n.outputs[0], tree.nodes.new("ShaderNodeOutputMaterial").inputs["Surface"])
    return out


cache = {}
for it in S["instances"]:
    li = int(it["light"])
    m = Matrix([[it[k][r] for k in "xyz"] + [it["t"][r]] for r in range(3)] + [[0, 0, 0, 1]])
    if li >= 0 and int(S["lights"][li]["kind"]) != 0:
        u, v, l = Vector(it["x"]), Vector(it["y"]), S["lights"][li]
        n = u.cross(v).normalized()
        data = bpy.data.lights.new("l", "AREA")
        data.shape, data.size, data.size_y = "RECTANGLE", 2 * u.length, 2 * v.length
        top = max(l["rad"]) or 1.0
        data.color = [c / top for c in l["rad"]]
        data.energy = top * np.pi * data.size * data.size_y
        ob = bpy.data.objects.new("l", data)
        x, y = u.normalized(), v.normalized()
        z = -n
        if x.cross(y).dot(z) < 0:
            x = -x
        ob.matrix_world = Matrix.Translation(it["t"]) @ Matrix((x, y, z)).transposed().to_4x4()
        hidden = bool(int(it["flags"]) & 2)
        ob.visible_camera = not hidden
        # CleverFX also hides it behind clear glass; light through hair is transmission to Cycles.
        ob.visible_transmission = not hidden or any(int(x["kind"]) == 11 for x in S["materials"])
        scene.collection.objects.link(ob)
        # The back of a panel in view is an opaque black card; hidden panels, like Cycles' area lights, have none.
        if hidden:
            continue
        c, card = Vector(it["t"]) - n * 0.002, bpy.data.meshes.new("card")
        card.from_pydata([c - u - v, c + u - v, c + u + v, c - u + v], [], [(0, 1, 2, 3)])
        black = bpy.data.materials.get("card") or bpy.data.materials.new("card")
        black.use_nodes = True
        black.node_tree.nodes.clear()
        em = black.node_tree.nodes.new("ShaderNodeEmission")
        em.inputs["Strength"].default_value = 0.0
        black.node_tree.links.new(em.outputs[0], black.node_tree.nodes.new("ShaderNodeOutputMaterial").inputs["Surface"])
        card.materials.append(black)
        back = bpy.data.objects.new("card", card)
        back.visible_shadow = not int(it["flags"]) & 18  # CleverFX: neither nocam nor noshadow blocks light
        scene.collection.objects.link(back)
        continue
    key = (it["v0"], it["t0"], it["mat"], tuple(it["col"]))
    if key not in cache:
        v0, nv, t0, nt = (int(it[k]) for k in ("v0", "nv", "t0", "nt"))
        v, t = verts[v0:v0 + nv], tris["i"][t0:t0 + nt]
        # CleverFX trusts the normals where a file winds a triangle the other way; Cycles lights the wrong side.
        c = v["p"][t]
        back = (np.cross(c[:, 1] - c[:, 0], c[:, 2] - c[:, 0]) * v["n"][t].sum(1)).sum(1) < 0
        t = np.where(back[:, None], t[:, ::-1], t)
        if int(S["materials"][int(it["mat"])]["kind"]) == 11:  # three vertices for each point of a strand
            first = np.append(np.flatnonzero(v["uv"][::3, 1] == 0), len(v) // 3)
            data = bpy.data.hair_curves.new("g")
            data.add_curves(np.diff(first).tolist())
            data.position_data.foreach_set("vector", v["p"].reshape(-1, 3, 3).mean(1).astype("f4").ravel())
            data.attributes.new("radius", "FLOAT", "POINT").data.foreach_set("value", v["uv"][::3, 0].astype("f4").copy())
            data.materials.append(material(S["materials"][int(it["mat"])], it["col"]))
            cache[key] = data
    if key not in cache:
        data = bpy.data.meshes.new("g")
        data.vertices.add(len(v))
        data.vertices.foreach_set("co", v["p"].ravel())
        data.loops.add(t.size)
        data.loops.foreach_set("vertex_index", t.astype("i4").ravel())
        data.polygons.add(len(t))
        data.polygons.foreach_set("loop_start", np.arange(0, t.size, 3, dtype="i4"))
        data.update(calc_edges=True)
        data.polygons.foreach_set("use_smooth", np.full(len(t), bool(it["smooth"])))
        if it["smooth"]:
            data.normals_split_custom_set_from_vertices(v["n"].tolist())
        data.materials.append(material(S["materials"][int(it["mat"])], it["col"]))
        cache[key] = data
    ob = bpy.data.objects.new("o", cache[key])
    ob.matrix_world = m
    ob.visible_camera = not int(it["flags"]) & 2
    ob.visible_shadow = not int(it["flags"]) & 18
    scene.collection.objects.link(ob)

C = S["camera"]
data = bpy.data.cameras.new("cam")
ob = bpy.data.objects.new("cam", data)
ob.matrix_world = Matrix.Translation(C["pos"]) @ Matrix((C["right"], C["up"], [-x for x in C["fwd"]])).transposed().to_4x4()
data.sensor_fit, data.angle_x, data.clip_start = "HORIZONTAL", 2 * float(np.arctan(C["tan_x"])), 0.001
if C["lens_radius"] > 0:
    data.dof.use_dof, data.dof.focus_distance = True, C["focus"]
    data.dof.aperture_fstop = data.lens * 1e-3 / (2 * C["lens_radius"])
scene.collection.objects.link(ob)
scene.camera = ob
world = scene.world = bpy.data.worlds.new("w")
world.use_nodes = True
bg = world.node_tree.nodes["Background"]
K = S["sky"]
if int(K["flags"]) & 1:  # physicalSky and sunDisk of shading.clvr, without clouds
    W, H = 2048, 1024
    phi, theta = (np.arange(W) + .5) / W * 2 * np.pi - np.pi, (np.arange(H) + .5) / H * np.pi - np.pi / 2
    dz = np.sin(theta)[:, None] * np.ones(W)
    d = np.stack([np.cos(theta)[:, None] * np.cos(phi), np.cos(theta)[:, None] * np.sin(phi), dz], -1)
    sun, solar, re = np.array(K["sun"]), np.array(K["solar"]), 6360.0
    air = lambda m, s: 2 * s / (m + np.sqrt(m * m + 2 * s / re))
    step = lambda a, b, x: (lambda t: t * t * (3 - 2 * t))(np.clip((x - a) / (b - a), 0, 1))
    br, bm = np.array([.0058, .0135, .0331]), .0019 * K["turbidity"]
    mu, z = np.clip(d @ sun, -1, 1), np.maximum(dz, 0)
    end = (2 * re * 60 + 3600) / (np.sqrt(re * re * z * z + 2 * re * 60 + 3600) + re * z)
    pr, pm = 3 * (1 + mu * mu) / 50.265484, (1 - .78 ** 2) / (12.566371 * np.maximum(1 + .78 ** 2 - 2 * .78 * mu, 1e-4) ** 1.5)
    oR, oM, light = np.zeros((H, W)), np.zeros((H, W)), np.zeros((H, W, 3))
    for i in range(7):
        a, b = i / 7, (i + 1) / 7
        ds, sp = end * (b * b - a * a), end * (b * b + a * a) / 2
        h = sp * z + sp * sp * (1 - z * z) / (2 * re)
        dr, dm = np.exp(-h / 8), np.exp(-h / 1.2)
        sz = sun[2] + sp * (mu - z * sun[2]) / re
        sr, sm = dr * air(np.maximum(sz, -.12), 8.), dm * air(np.maximum(sz, -.12), 1.2)
        tr = np.exp(-(br * (oR + .5 * dr * ds + sr)[..., None] + (1.12 * bm * (oM + .5 * dm * ds + sm))[..., None]))
        light += tr * (br * (pr * dr)[..., None] + (bm * pm * dm)[..., None]) * (ds * (sz > -np.sqrt(2 * h / re)))[..., None]
        oR, oM = oR + dr * ds, oM + dm * ds
    light = light * solar * 4.4 + np.array([.012, .018, .033]) * (.45 + z * .55)[..., None]
    low = (step(0, .16, -dz) * (dz < 0))[..., None]
    light = (light * (1 - low) + np.array([.042, .057, .066]) * low) * K["exposure"]
    irr = solar * np.exp(-(br * air(max(sun[2], 0), 8.) + bm * 1.12 * air(max(sun[2], 0), 1.2))) * 4.4 * K["exposure"] * step(-.01, .015, sun[2])
    img = bpy.data.images.new("sky", W, H, float_buffer=True, is_data=True)
    img.pixels.foreach_set(np.concatenate([light, np.ones((H, W, 1))], -1).astype("f4").ravel())
    img.pack()
    env = world.node_tree.nodes.new("ShaderNodeTexEnvironment")
    env.image = img
    co = world.node_tree.nodes.new("ShaderNodeTexCoord")
    flip = world.node_tree.nodes.new("ShaderNodeVectorMath")
    flip.operation = "MULTIPLY"
    flip.inputs[1].default_value = (1, -1, 1)
    world.node_tree.links.new(co.outputs["Generated"], flip.inputs[0])
    world.node_tree.links.new(flip.outputs[0], env.inputs["Vector"])
    world.node_tree.links.new(env.outputs[0], bg.inputs[0])
    lamp = bpy.data.lights.new("sun", "SUN")
    lamp.angle, lamp.energy, lamp.color = 2 * float(np.arccos(K["sun_cos"])), max(irr), [float(c / max(irr)) for c in irr]
    ob = bpy.data.objects.new("sun", lamp)
    ob.matrix_world = (-Vector(sun)).to_track_quat("-Z", "Y").to_matrix().to_4x4()
    scene.collection.objects.link(ob)
elif hdri != "-":
    env = world.node_tree.nodes.new("ShaderNodeTexEnvironment")
    env.image = bpy.data.images.load(hdri)
    rot = world.node_tree.nodes.new("ShaderNodeMapping")
    co = world.node_tree.nodes.new("ShaderNodeTexCoord")
    rot.inputs["Rotation"].default_value[2] = -S["sky"]["hdri_rot"]
    # Cycles puts azimuth 0 at u = 0.5 and runs the other way round: mirror y.
    rot.inputs["Scale"].default_value = (1, 1, 1)
    world.node_tree.links.new(co.outputs["Generated"], rot.inputs["Vector"])
    flip = world.node_tree.nodes.new("ShaderNodeVectorMath")
    flip.operation = "MULTIPLY"
    flip.inputs[1].default_value = (1, -1, 1)
    world.node_tree.links.new(rot.outputs[0], flip.inputs[0])
    world.node_tree.links.new(flip.outputs[0], env.inputs["Vector"])
    world.node_tree.links.new(env.outputs[0], bg.inputs[0])
    bg.inputs[1].default_value = S["sky"]["hdri_strength"]
else:
    bg.inputs[0].default_value = (*[(a + b) / 2 for a, b in zip(S["sky"]["zenith"], S["sky"]["nadir"])], 1)

scene.render.engine = "CYCLES"
prefs = bpy.context.preferences.addons["cycles"].preferences
prefs.compute_device_type = backend
prefs.get_devices()
for d in prefs.devices:
    d.use = d.type == backend
c = scene.cycles
c.device, c.use_adaptive_sampling, c.use_denoising = "GPU", False, False
c.max_bounces, c.diffuse_bounces, c.glossy_bounces, c.transmission_bounces = (int(S[k]) for k in ("max_depth", "diffuse", "glossy", "transmission"))
c.caustics_refractive, c.caustics_reflective, c.blur_glossy = True, True, 0.0
c.sample_clamp_direct, c.sample_clamp_indirect = 0.0, S["clamp"]
c.pixel_filter_type = "BOX"
scene.cycles_curves.shape = "THICK_LINEAR"  # straight segments, as CleverFX draws; twice as fast here as the smooth ones
r = scene.render
r.use_persistent_data, r.resolution_percentage = True, 100
r.image_settings.file_format, r.image_settings.color_depth = "OPEN_EXR", "32"
scene.view_settings.view_transform = "Raw"
print("RACE devices", [(d.name, d.type) for d in prefs.devices if d.use], bpy.app.version_string, flush=True)
for job in [j for j in jobs if j.startswith("edit:")]:
    # edit:WxH:SPP:N: change a roughness, move an object, render with OIDN on the GPU and write a PNG, N times each
    _, size, spp, reps = job.split(":")
    r.resolution_x, r.resolution_y = map(int, size.split("x"))
    c.samples, c.use_denoising, c.denoiser, c.denoising_use_gpu = int(spp), True, "OPENIMAGEDENOISE", True
    r.image_settings.file_format, r.image_settings.color_depth, r.filepath = "PNG", "8", prefix + "-edit.png"
    scene.view_settings.view_transform = "AgX"
    node = next(n for m in bpy.data.materials if m.use_nodes for n in m.node_tree.nodes if n.type == "BSDF_PRINCIPLED")
    thing = next(o for o in scene.objects if o.type == "MESH")
    for what in ("material", "move"):
        ms = []
        for i in range(int(reps) + 2):
            t = perf_counter()
            if what == "material":
                node.inputs["Roughness"].default_value = 0.1 + 0.05 * (i % 10)
            else:
                thing.location.z += 0.01
            bpy.ops.render.render(write_still=True)
            ms.append((perf_counter() - t) * 1e3)
        ms = sorted(ms[2:])
        print("RACE edit", what, job, "median ms %.1f best %.1f" % (ms[len(ms) // 2], ms[0]), flush=True)
    c.use_denoising = False
    r.image_settings.file_format, r.image_settings.color_depth = "OPEN_EXR", "32"
    scene.view_settings.view_transform = "Raw"
for job in [j for j in jobs if not j.startswith("edit:")]:
    size, spp, reps, *seed = job.split(":")
    r.resolution_x, r.resolution_y = map(int, size.split("x"))
    c.samples, c.seed = int(spp), int(seed[0]) if seed else 0
    ms = []
    for _ in range(int(reps)):
        t = perf_counter()
        bpy.ops.render.render()
        ms.append(round((perf_counter() - t) * 1e3, 1))
    print("RACE", job, json.dumps(ms), flush=True)
    path = f"{prefix}-{spp}"
    bpy.data.images["Render Result"].save_render(path + ".exr")
    img = bpy.data.images.load(path + ".exr")
    img.colorspace_settings.name = "Non-Color"
    px = np.empty(len(img.pixels), "f4")
    img.pixels.foreach_get(px)
    a = px.reshape(r.resolution_y, r.resolution_x, -1)[:, :, :3]
    with open(path + ".pfm", "wb") as f:
        f.write(f"PF\n{r.resolution_x} {r.resolution_y}\n-1.0\n".encode() + a.astype("<f4").tobytes())
    bpy.data.images.remove(img)
    Path(path + ".exr").unlink()
