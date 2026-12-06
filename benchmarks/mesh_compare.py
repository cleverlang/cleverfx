"""Generate a shared 524,288-triangle scene for local renderer comparisons."""

import argparse
import math
from pathlib import Path


CFX = """camera pos 4.0 -6.4 4.3 target 0 0 0 lens 40
hdri path flat.hdr strength 1
bounces diffuse 4 glossy 4 transmission 4 total 4 clamp 10000 rr 0
material ceramic lambert col 0.38 0.47 0.54
mesh path ripples.obj mat ceramic
"""

JOLT = """ripple = import("ripples.obj", as="ripples") | mat("ceramic", base=(0.38,0.47,0.54), rough=0.85)
rig = env("flat.hdr", ev=0)
camera(lens=40, pos=(4.0,-6.4,4.3), target=(0,0,0), fstop=0)
render(engine="pt", res=(1920,1080), spp=32, bounces=4, denoise="off", bloom=0, strict=false)
"""

BLENDER = """import sys
from pathlib import Path
from time import perf_counter

import bpy
from mathutils import Vector

out = Path(sys.argv[sys.argv.index("--") + 1]).resolve()
started = perf_counter()
bpy.ops.object.select_all(action="SELECT")
bpy.ops.object.delete(use_global=False)
bpy.ops.wm.obj_import(filepath=str(out.parent / "ripples.obj"), forward_axis="NEGATIVE_Y", up_axis="Z")
geometry = bpy.context.selected_objects[0]
surface = bpy.data.materials.new("Ceramic")
surface.use_nodes = True
nodes = surface.node_tree.nodes
nodes.clear()
diffuse = nodes.new("ShaderNodeBsdfDiffuse")
diffuse.inputs["Color"].default_value = (0.38, 0.47, 0.54, 1.0)
finish = nodes.new("ShaderNodeOutputMaterial")
surface.node_tree.links.new(diffuse.outputs["BSDF"], finish.inputs["Surface"])
geometry.data.materials.append(surface)
scene = bpy.context.scene
camera = bpy.data.objects.new("Camera", bpy.data.cameras.new("Camera"))
scene.collection.objects.link(camera)
camera.location = (4.0, -6.4, 4.3)
camera.rotation_euler = (-Vector(camera.location)).to_track_quat("-Z", "Y").to_euler()
camera.data.lens = 40
camera.data.sensor_width = 36
scene.camera = camera
scene.world.use_nodes = True
world_nodes = scene.world.node_tree.nodes
sky = world_nodes.new("ShaderNodeTexEnvironment")
sky.image = bpy.data.images.load(str(out.parent / "flat.hdr"))
scene.world.node_tree.links.new(sky.outputs["Color"], world_nodes.get("Background").inputs[0])
scene.render.engine = "CYCLES"
scene.cycles.device = "GPU"
prefs = bpy.context.preferences.addons["cycles"].preferences
prefs.compute_device_type = "METAL"
prefs.get_devices()
if not any(dev.type == "METAL" for dev in prefs.devices):
    raise RuntimeError("Metal Cycles device unavailable")
for dev in prefs.devices:
    dev.use = dev.type == "METAL"
scene.cycles.samples = 32
scene.cycles.max_bounces = 4
scene.cycles.use_adaptive_sampling = False
scene.cycles.use_denoising = False
scene.render.resolution_x = 1920
scene.render.resolution_y = 1080
scene.render.resolution_percentage = 100
scene.render.image_settings.file_format = "PNG"
scene.render.filepath = str(out)
ready = perf_counter()
bpy.ops.render.render(write_still=True)
finished = perf_counter()
print(f"CYCLES setup_ms={(ready-started)*1000:.1f} render_wall_ms={(finished-ready)*1000:.1f}", flush=True)
"""


def mesh(path, divisions=512):
    step = 4.0 / divisions
    n = divisions + 1
    with path.open("w", encoding="utf-8") as out:
        for j in range(n):
            y = j * step - 2.0
            for i in range(n):
                x = i * step - 2.0
                z = 0.42 * math.sin(1.65*x) * math.cos(1.7*y) + 0.09 * math.sin(4*x + 3*y)
                out.write(f"v {x:.7f} {y:.7f} {z:.7f}\n")
        for j in range(n):
            y = j * step - 2.0
            for i in range(n):
                x = i * step - 2.0
                dx = 0.693 * math.cos(1.65*x) * math.cos(1.7*y) + 0.36 * math.cos(4*x + 3*y)
                dy = -0.714 * math.sin(1.65*x) * math.sin(1.7*y) + 0.27 * math.cos(4*x + 3*y)
                length = math.hypot(dx, dy, 1.0)
                out.write(f"vn {-dx/length:.7f} {-dy/length:.7f} {1.0/length:.7f}\n")
        out.write("s 1\n")
        for j in range(divisions):
            for i in range(divisions):
                a = 1 + j*n + i
                b, c, d = a + 1, a + n, a + n + 1
                out.write(f"f {a}//{a} {b}//{b} {d}//{d}\nf {a}//{a} {d}//{d} {c}//{c}\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    args.directory.mkdir(parents=True, exist_ok=True)
    mesh(args.directory / "ripples.obj")
    (args.directory / "flat.hdr").write_bytes(b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 4 +X 4\n" + bytes((246, 246, 246, 127)) * 16)
    (args.directory / "ripples.cfx").write_text(CFX)
    (args.directory / "ripples.jolt").write_text(JOLT)
    (args.directory / "cycles.py").write_text(BLENDER)
