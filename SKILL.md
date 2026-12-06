---
name: cleverfx
description: Author, inspect, and render CleverFX scenes in CleverLang. Use for scene geometry, lighting, cameras, animation, and render verification.
---

Read [SPEC.md](SPEC.md) first. Use [kinetic_vault](examples/kinetic_vault/src/main.clvr) for studio lighting and animation and [waterpark_pov](examples/waterpark_pov/src/main.clvr) for procedural layouts and a moving POV.

1. Create a CleverLang package with `src/main.clvr` and a `cleverfx` path dependency. Build the scene in `runScene(out)` and keep handles for animated objects.
2. Run `./cleverfx lint <scene> --strict`. Address the reported IR lines and frame indices before rendering. Camera clearance is checked on every frame. Assembly overlap candidates are checked in frame zero. For deliberate joins in hand-authored IR, use `# lint: allow-overlap` on the primitive.
3. Run `./cleverfx preview <scene> --strict --frames 1 --out out/preview.mp4`. Read the pixel verdict on stdout and inspect the frame for composition. Increase `--frames` to test motion and exposure changes.
4. Render the final shot with `./cleverfx render <scene> --strict --spp 64 --grade film --out out/final.mp4`. Use `--dump-frame N FILE.png` to export a still.

Set `CLEVER_BIN` to the CleverLang compiler and `OIDN_LIB` to the Open Image Denoise library. Run `./cleverfx build` once before rendering on Apple Silicon. Strict video verification uses FFmpeg on PATH.

For MCP, register the absolute path to `cleverfx` as the stdio command with args `["mcp"]`. Call `spec`, then `inspect` and `preview` before `render`. Pass a repo-relative or absolute `path`, or a complete CleverLang program in `source`. Only evaluate source you trust, since the compiler runs it as a local program. MCP `render` accepts .mp4, .png, .jpg, or .ppm output paths and defaults to strict mode.
