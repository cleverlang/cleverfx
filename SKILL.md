---
name: cleverfx
description: Author, lint, inspect, query, and GPU path-trace 3D scenes and short films with CleverFX (Apple Silicon Metal 4 + Hardware RT + OIDN + AgX, 100% CleverLang, sandboxed by default).
---

# CleverFX Skill (`0.1.0-preview`)

CleverFX is a programmable GPU path tracer authored in CleverLang (`.clvr`) and rendered on Apple Silicon Metal 4 with hardware ray tracing, OpenImageDenoise (OIDN), and AgX/film color grading. All host tooling is 100% CleverLang — no Python or Blender installation is required.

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

## Sandboxing (ON by Default)

Every `render`, `preview`, `lint`, `inspect`, `ask`, `session`, `mcp`, and `viewport` run is **sandboxed by default**:
- **Compiler & Kernel Seatbelt:** `.clvr` scenes compile with `clever --sandbox` (macOS Seatbelt `(deny default)`), and binaries linking `Fs` or `Net` capabilities are rejected before execution. Scenes emit IR purely via `Out`.
- **IR & Renderer Path Jail:** Asset paths (`mesh`, `hdri`, `volume`, `take`, material texture maps, character audio) are validated in IR and `realpath()`-jailed inside `cleverfx-rt` to the scene's `--asset-dir` (or temporary embedded geometry directory). Traversal (`..`), absolute paths outside the scene directory, and symlink escapes are blocked.
- **Plugin Capabilities:** Scene `clever.toml` dependencies specify `caps = []` to deny ambient capabilities at compile time.
- Only pass `--no-sandbox` if you explicitly need a trusted local scene to read assets outside its directory.

## Live Viewport & MCP Server

- **Interactive viewport (`127.0.0.1` only):**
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
