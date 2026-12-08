---
name: cleverfx
description: Author, inspect, and render CleverFX scenes in CleverLang. Use for scene geometry, lighting, cameras, animation, and render verification.
---

Read [SPEC.md](SPEC.md) first. Use [CleverFX Studio](examples/cleverfx_studio/src/main.clvr) for `placeOn`, beveled `text3d`, `lathe`, `sweep`, Loop subdivision, HDRI, and depth of field. Use [Waterpark POV v2](examples/waterpark_pov_v2/src/main.clvr) for swept geometry, `heightfield`, metaballs, `sunSky`, `haze`, `water`, `roll`, `shutter`, and procedural `pattern` materials. See [mesh showcase](examples/mesh_showcase/src/main.clvr) for OBJ/GLB and texture imports.

1. Create a CleverLang package with `src/main.clvr` and a `cleverfx` path dependency. Build the scene in `runScene(out) { .. }` and keep handles for animated objects. Block bodies are receiver lambdas, so call builders unqualified (`at(v3(..)) { sphere(..) }`, `animate(72u32, 24u32) { f, t -> set(obj, Pose(..)) }`). Write reusable pieces as `fun Scene.name(&mut this, ..)`. Register procedural geometry with `triMesh` or the direct scene methods. Use `mesh(Mesh(...))` for file assets.
2. Run `./cleverfx lint <scene>` for a budget, sampled lights, and primitive camera clearance on every frame. `--strict` makes issues fail the command. Assembly overlap candidates are checked in frame zero. For deliberate joins in authored IR, annotate `# lint: allow-overlap`. Inspect triangle-mesh clearance and contacts in a render.
3. Run `./cleverfx preview <scene> --strict --frames 1 --out out/preview.mp4`. Read the pixel verdict and inspect the image. Increase `--frames` to review motion and exposure.
4. Render with `./cleverfx render <scene> --strict --spp 48 --oidn-q high --grade film --out out/final.mp4`. Add `--wavefront` for the compact backend. Repeat `--dump-frame N FILE.png` for pre-encode hero stills.

Set `CLEVER_BIN` and `OIDN_LIB`. Run `./cleverfx build` before rendering on Apple Silicon. The strict video oracle uses FFmpeg on PATH.

For MCP, register the absolute path to `cleverfx` as the stdio command with args `["mcp"]`. Call `spec`, `inspect`, and `preview` before `render`. Pass a repo-relative or absolute `path`, or a complete trusted CleverLang program in `source`. MCP `render` accepts `.mp4`, `.png`, `.jpg`, or `.ppm` output paths and defaults to strict mode. For iteration, prefer the warm-session tools:
- `ask` places and checks objects without rendering: `bounds`, `screen`, `contact` (signed gap), `ray`, and `auto_frame`.
- `render_view` with `profile: "fast"` returns a 1080p frame in about 60–170 ms once the session is warm; `final` takes about 250–400 ms. Pass `view` to try a camera without editing the scene, `profile: "fast"` for blocking, and `continue: true` to add samples to the last frame.
- `pick` names the object under a pixel.
