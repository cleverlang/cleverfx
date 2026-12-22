# `cleverfx_dsl` — Ergonomic Pure-Safe CleverFX DSL

`src/dsl/` provides a 100% pure safe CleverLang DSL layer (`cleverfx_dsl`) over `cleverfx` with **zero C/Obj-C/Metal/Python/Bash**, **zero `unsafe`**, and **zero `extern`**.

## Modules

| File | Purpose |
|---|---|
| `entry.clvr` | Zero-ceremony entrypoints: `scene(io.out) { ... }`, `film(io.out, frames, fps, setup) { f, t -> ... }` |
| `color.clvr` | Physically accurate sRGB→linear `hex`, blackbody `kelvin(1500..12000)`, `deg`, `lerp3`, `v3x`, `v3y`, `v3z` |
| `builders.clvr` | Camera, geometry & spatial combinators: `cam`, `orbitCam`, `ball`, `block`, `pillar`, `ground`, `place`, `grid`, `ring`, `arc`, `stack` |
| `lights.clvr` | Auto-aimed physical lighting (`u x v == +n`): `keyLight`, `fillLight`, `rimLight`, `spot`, `bulb`, `sun`, `studioRig` |
| `mats.clvr` | Material shorthands (`matte`, `gloss`, `metalMat`, `glassMat`, `glow`, `furMat`) & presets (`brushedGold`, `brushedTitanium`, `crystalGlass`, `matteObsidian`, `warmStudioPaper`) |

## Naming & CleverLang Compatibility Notes

- **`scene(io.out) { ... }` / `film(io.out, ...)`:** CleverLang SPEC-v3 §4.5 restricts `Io` to `main(io: Io)` so helper functions take `&mut Out` directly (no manual `val (sout, _, _, _, _, _, _, _) = io; var out = sout;` boilerplate!).
- **`ground(mat, z, size)`:** `Scene.floor(z, half, mat)` already exists in `src/scene/scene.clvr:619`, so `ground` avoids colliding with the inherent method while `floor` stays directly callable.
- **`hsv(h, s, v)`:** Already exported by `src/math/math.clvr:20` (`h` in `[0, 1]`), left unshadowed so `import cleverfx.*; import cleverfx_dsl.*` never conflicts.
- **`metalMat(col, rough, coat)`:** `Metal` has no separate `coat` field in `src/types/types.clvr`; `coat` maps cleanly to `Metal.wetness` (dielectric clearcoat layer).
- **`place(pos, rotDeg, scale) { ... }`:** Always translates via `Scene.at(pos)`. When invoked inside `animate`/`film`, `rotDeg` and `scale` are also emitted as per-frame `Pose` overrides for every primitive created inside the block.
- **Oriented softboxes:** Verified right-handed winding (`u x v == +n`) against `runtime/stream.h` and `engine/src/scene/scene.clvr`, ensuring `keyLight`/`fillLight`/`rimLight` always shine directly toward `aim`.

## Before vs After

### Before (raw `cleverfx` — verbose wrappers, manual orthonormal vectors, manual Io tuple)
```clvr
fun main(io: Io): U8 {
  val (sout, _, _, _, _, _, _, _) = io
  var out = sout
  runScene(out) {
    camera(Cam(pos = v3(-3.1f32, -5.8f32, 3.3f32), target = v3(0.05f32, 0.0f32, 1.26f32), lens = 42.0f32, fstop = 2.8f32, focus = v3(0.05f32, 0.0f32, 1.26f32)))
    rectLight(v3(4.29f32, -3.91f32, 5.62f32), v3(1.03f32, 1.09f32, 0.0f32), v3(0.66f32, -0.62f32, -1.19f32), rgb(18.0f32, 10.48f32, 6.03f32), true, true)
    val gold = metal(Metal(col = rgb(0.94f32, 0.72f32, 0.36f32), rough = 0.22f32, aniso = 0.55f32))
    box(Box(c = v3(-0.36f32, 0.16f32, 1.38f32), half = v3(0.48f32, 0.21f32, 1.10f32), mat = gold))
    sphere(Sphere(c = v3(0.76f32, -0.34f32, 0.80f32), r = 0.52f32, mat = glass(Glass(col = rgb(0.96f32, 0.99f32, 1.0f32), ior = 1.58f32, abbe = 28.0f32))))
  }
}
```

### After (`cleverfx_dsl` — 15-line poster hero shot)
```clvr
fun main(io: Io): U8 = scene(io.out) {
  bounces(Bounces(diffuse = 4u32, glossy = 6u32, trans = 10u32, total = 12u32, clamp = 12.0f32))
  sky(Sky(zenith = hex(0x090C14u32), nadir = hex(0x040508u32)))
  orbitCam(v3(0.05f32, 0.0f32, 1.26f32), dist = 7.6f32, azDeg = -28.0f32, elDeg = 16.0f32, lens = 42.0f32, fstop = 2.8f32)
  studioRig(v3(0.15f32, 0.0f32, 1.25f32), keyKelvin = 3800.0f32, rimKelvin = 8600.0f32, scale = 1.15f32)
  val obsidian = matteObsidian()
  val gold = brushedGold()
  val titanium = brushedTitanium()
  val crystal = crystalGlass()
  val lamp = glow(kelvin(2600.0f32), 14.0f32)
  ground(obsidian)
  block(v3z(0.14f32), v3(3.1f32, 2.4f32, 0.28f32), obsidian)
  block(v3(-0.36f32, 0.16f32, 1.38f32), v3(0.96f32, 0.42f32, 2.20f32), gold)
  ball(v3(0.76f32, -0.34f32, 0.80f32), 0.52f32, crystal)
  torus(Torus(c = v3(-0.36f32, 0.72f32, 1.48f32), axis = 121u8, major = 1.08f32, minor = 0.038f32, mat = titanium))
  ball(v3(-1.12f32, 0.58f32, 0.46f32), 0.18f32, lamp)
}
```

## Quick Cheatsheet

```toml
# clever.toml
[deps]
cleverfx = { path = "../../.." }
cleverfx_dsl = { path = "../../../src/dsl" }
```

- **Entry:** `scene(io.out) { ... }`, `film(io.out, frames, fps, setup) { f, t -> ... }`
- **Color & units:** `hex(0xRRGGBBu32)`, `kelvin(4800.0f32)`, `deg(30.0f32)`, `lerp3(a, b, t)`, `v3x(x)`, `v3y(y)`, `v3z(z)`
- **Camera:** `cam(pos, target, lens, fstop, focus, roll)`, `orbitCam(target, dist, azDeg, elDeg, lens, fstop)`
- **Geometry:** `ball(at, r, mat)`, `block(at, size, mat)`, `pillar(at, r, h, mat)`, `ground(mat, z, size)`
- **Layout:** `place(pos, rotDeg, scale) { ... }`, `grid(nx, ny, dx, dy) { ix, iy -> ... }`, `ring(n, r) { i, ang -> ... }`, `arc(n, r, startDeg, endDeg) { i, ang -> ... }`, `stack(n, dz) { i -> ... }`
- **Lights:** `keyLight`, `fillLight`, `rimLight`, `spot`, `bulb`, `sun`, `studioRig`
- **Materials:** `matte`, `gloss`, `metalMat`, `glassMat`, `glow`, `furMat` + presets `brushedGold()`, `brushedTitanium()`, `crystalGlass()`, `matteObsidian()`, `warmStudioPaper()`

## Showcases

- `examples/dsl_showcase/studio_monolith/` — brushed gold monolith, titanium halo, dispersive crystal sphere, kelvin studio rig
- `examples/dsl_showcase/kinetic_ring/` — procedural `ring` + `stack` sculpture alternating brass, cobalt, prism glass, and kelvin beacons
- `examples/dsl_showcase/prism_gallery/` — 4x3 `grid` gallery with gloss lacquer pedestals, crystal orbs, and interpolated `hex` glow accents

## Verification

- `$CLEVER_BIN check` passed on all 5 modules in `src/dsl/*.clvr`, `examples/fur_creature/src/main.clvr` (root `cleverfx` unaffected), and all 3 showcase scenes.
- `studio_monolith`, `kinetic_ring`, and `prism_gallery` rendered via `cleverfx render --no-sandbox --w 640 --h 360 --spp 8` (`cleverfx-live`) to `/tmp/dsl_verify/*.png`.
- Zero `unsafe`, zero `extern`, zero C/Obj-C/Metal/Python/Bash files.
