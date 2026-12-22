---
name: cleverfx
description: Author, lint, inspect, query, and GPU path-trace 3D scenes and short films with CleverFX (Apple Silicon Metal 4 + Hardware RT + OIDN + AgX, sandboxed by default).
---

# CleverFX Skill (`0.1.0-preview`)

CleverFX is a programmable GPU path tracer authored in CleverLang (`.clvr`) and rendered on Apple Silicon Metal 4 with hardware ray tracing, OpenImageDenoise (OIDN), and AgX/film color grading. No Python or Blender installation is required.

## First-Time Check & Project Setup

```bash
cleverfx doctor                                   # verify compiler, Metal libs, OIDN, AgX LUT, sandbox
cleverfx init my-shot --template studio           # templates: studio | optics | anim
cleverfx spec                                     # print the complete DSL + CLI reference
cleverfx spec my-shot                             # include any plugins my-shot depends on
```

## Core Agent Workflow (Always Follow This Loop)

Never render blind. Always iterate in this order:

1. **Scaffold or edit** `my-shot/src/main.clvr` (import `std.*` and `cleverfx.*`).
2. **Static lint (zero GPU cost):**
   ```bash
   cleverfx lint my-shot --strict
   ```
   Catches missing camera/lights, out-of-frame subjects, bad dimensions, and invalid paths in milliseconds.
3. **Query geometry & framing mathematically (zero GPU cost):**
   ```bash
   cleverfx ask my-shot "objects" "bounds all" "screen all"
   cleverfx ask my-shot "auto_frame all"
   cleverfx ask my-shot "contact sphere#0 box#0"
   ```
   Use `auto_frame` / `screen` to confirm every hero object sits inside the frame before spending GPU time.
4. **Fast 720p preview with strict numerical oracle:**
   ```bash
   cleverfx preview my-shot --frames 1 --strict --out my-shot/preview.png
   ```
   `--strict` runs CleverFX's pure-CleverLang 9-invariant numerical oracle (`not_black`, `not_blown_out`, `dynamic_range`, `mean_luminance`, `edge_energy`, `color_sanity`, `temporal_stability`, `no_nan_inf`, `non_empty`) and exits nonzero if any invariant fails.
5. **Inspect the preview image visually**, refine geometry/materials/lighting/camera, and repeat steps 2–4.
6. **Final production render (1080p/4K, higher SPP, AgX or film grade):**
   ```bash
   cleverfx render my-shot --w 1920 --h 1080 --spp 64 --grade agx --strict --out my-shot/final.mp4
   ```
   For a single still image, pass a `.png`, `.jpg`, or `.ppm` path to `--out`:
   ```bash
   cleverfx render my-shot --frames 1 --w 1920 --h 1080 --spp 64 --grade agx --strict --out my-shot/still.png
   ```

## Live Renderer: Iterate in Milliseconds

`cleverfx live` (or the MCP tool `live`) keeps the scene on the GPU. Load once, then edit and look; use it for every look, layout and camera decision, and write the values you settle on back into the `.clvr` source.

One JSON object per line in, one reply per line out:

```json
{"op":"load","scene":"/abs/my-shot"}
{"op":"render","out":"/abs/a.png","w":960,"h":540,"spp":16,"see":8}
{"op":"set","edits":[{"material":"gold","rough":0.25},{"obj":3,"pos":[0,0,0.4],"rot":[0,0,0.3]}]}
{"op":"render","out":"/abs/b.png","view":{"frame":["gold",3],"az":30,"el":15,"fill":0.8},"exposure":"auto"}
{"op":"vary","out":"/abs/sheet.png","w":320,"h":180,"variants":[{"edits":[{"material":"gold","rough":0.1}]},{"view":{"frame":"all","az":60}}]}
{"op":"animate","out":"/abs/a.mp4","w":960,"h":540,"spp":16,"from":0,"to":47}
{"op":"objects"}   {"op":"reset"}   {"op":"stats"}
```

- **Check numbers before pixels.** `see` lists the largest visible objects with pixel boxes and their share of the picture; `luma` is the 5/50/95 percent brightness (0-255); `clipped` is the share of pure white. An object missing from `see` is hidden or out of frame.
- **`set` is absolute** (offsets from the authored pose, not the last edit). `reset` returns to the source.
- **Compare with `vary`**, one sheet of up to dozens of options, instead of rendering them one by one.
- **`load` again after editing the source.** Unchanged geometry is reused.
- **Read `not_rendered`.** The live renderer draws glTF transparency and emission, rigged characters, simulated cloth (`load` bakes it once), simulation takes, `volume` smoke, `dustpuff` dust, light-traced caustics from emitters flagged `caustics`, and the `overlay` and `canvas2d` layers (`"overlay": false` leaves them out). `"time": seconds` on a render picks the instant. What a scene uses and it skips is named there. `cleverfx render` runs the same renderer (and an older one, saying why, for options this one lacks), so what you preview is what you get. `animate` takes the film options too: `grade` (`none`, `agx`, `film`, `film-agx`), `codec` (`hevc`, `h264`), `bitrate`, `stills` (`[{"frame":0,"out":"/abs/a.png"}]`, with or without a film), and `to` alone for a scene without a stream.

## Sandboxing (ON by Default)

Every `render`, `preview`, `lint`, `inspect`, `ask`, `session`, `mcp`, and `viewport` run is **sandboxed by default**:
- **Compiler & Kernel Seatbelt:** `.clvr` scenes compile with `clever --sandbox` (macOS Seatbelt `(deny default)`), and binaries linking `Fs` or `Net` capabilities are rejected before execution. Scenes emit IR purely via `Out`.
- **IR & Renderer Path Jail:** Asset paths (`mesh`, `hdri`, `volume`, `take`, material texture maps, character audio) are validated in IR and `realpath()`-jailed inside `cleverfx-rt` to the scene's `--asset-dir` (or temporary embedded geometry directory). Traversal (`..`), absolute paths outside the scene directory, and symlink escapes are blocked.
- **Plugin Capabilities:** Scene `clever.toml` dependencies specify `caps = []` to deny ambient capabilities at compile time.
- Only pass `--no-sandbox` if you explicitly need a trusted local scene to read assets outside its directory.

## Live Viewport & MCP Server

- **Interactive viewport (`127.0.0.1` only, experimental, no timeline yet):**
  ```bash
  cleverfx viewport my-shot --port 8765
  ```
- **Stdio MCP server (7 tools: `spec`, `inspect`, `preview`, `render`, `render_view`, `pick`, `ask`):**
  ```bash
  cleverfx mcp
  ```
- **Warm GPU JSON-lines daemon (for rapid multi-view iteration):**
  ```bash
  cleverfx session
  ```

## Plugins

```bash
cleverfx plugin init my-geo --kind geometry       # kinds: geometry | sim | shader | pass | oracle
cleverfx plugin validate ./my-geo
cleverfx plugin list my-shot --strict
cleverfx plugin fetch my-shot                     # download & SHA-256 verify pinned assets
```

## Modelling and Hair in Two Minutes

```
var b = polyBox(v3(1.0f32, 2.0f32, 0.6f32), null, 3u32)          // a coarse cage
b.extrude(0.4f32, 0.05f32) { c, n -> n.z > 0.9f32 && c.y.abs() < 0.5f32 }   // pick faces by centre and normal
b.crease(0.5f32) { p, q -> p.z < 0.0f32 && q.z < 0.0f32 }
b.mapBox(1.0f32)                                                  // texture coordinates, after the edits
val smooth = b.subdivided(3u32)
poly(smooth, brick)
var coat = growHair(smooth.toTriMesh(), 60000u32) { p, n -> 0.1f32 }   // metres; 0 is bare
coat.comb { p, n -> v3(0.0f32, 0.0f32, -0.6f32) }
coat.clump(0.06f32); coat.frizz(0.01f32)
hair(coat, hairMat(HairMat(melanin = 0.6f32)))                    // or col = rgb(..) for a dyed coat
```

- Start with few strands (10,000) while you groom; thicken them (`radius`) to keep the coat closed, then raise the count.
- Pale or white hair is lit through many strands: set `Bounces(glossy = 16u32, trans = 16u32, total = 16u32)`.
- Examples: `examples/poly_workshop`, `examples/fur_creature`. The full lists are in `SPEC.md`.

## Useful Renderer Flags

- `--w W --h H` — resolution (default `1920x1080`; `preview` defaults to `1280x720`)
- `--spp N` — samples per pixel (`preview`: `16`; final stills/video: `48`–`128`)
- `--frames N --fps F` — animation length & framerate
- `--grade none|film|agx|film-agx` — color transform (`agx` uses bundled AgX Base sRGB LUT)
- `--denoiser oidn|metalfx|none` (`--oidn-q fast|balanced|high`)
- `--profile fast|final|path` — 1-spp previs, 4–8 spp + high OIDN, or full path tracer
- `--wavefront` — wavefront GPU backend (faster on heavy glass/optics scenes)
- `--strict` — enforce 9-invariant numerical oracle on output image/video

## Authoring Rules of Thumb

- Always read `cleverfx spec` when unsure of a DSL record field or material parameter.
- In CleverLang floats use the `f32` suffix (`1.0f32`), unsigned ints use `u32` (`24u32`), and negative literals in subtraction or unary position can be written `-1.5f32` or `0.0f32 - x`.
- Keep scenes pure: `val (sout, _, _, _, _, _, _, _) = io` — never borrow `fs` or `net` in scene code so the scene stays sandbox-compatible.
- Place any `.glb`, `.obj`, `.hdr`, `.png`, `.cfxvol`, or `.cfxtake` assets inside the scene's own directory (e.g. `my-shot/assets/`) so the sandbox asset jail allows them cleanly.
