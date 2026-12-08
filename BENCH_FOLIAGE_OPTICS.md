# CleverFX thin-sheet foliage optics: bench and notes

Branch `feat/cfx-foliage-optics`, from v1.1.0. Measured on an M5 Max whose GPU was shared with other agents at 99–100% utilisation, so absolute timings are noisy. The ratios between runs taken back to back are what matter.

## What was built

The new material is `Foliage(col, rough, ior, translucency, transTint, leafVar)`, IR `material NAME leaf ...`, material type `M_LEAF = 8`. It is one BSDF that all three integrators share: the CleverLang megakernel, the wavefront kernel and the optics megakernel.

| Lobe | Model |
|---|---|
| Waxy cuticle | GGX specular with F0 = ((ior−1)/(ior+1))², which is 0.038 at ior 1.48; `rough` 0.24–0.35 |
| Chlorophyll front/back reflection | Lambertian ρ = `col` (multiplied by the mesh texture), scaled by (1 − F) |
| Diffuse transmission | Lambertian into the opposite hemisphere, τ = clamp(`translucency` · `transTint` ⊙ ρ, 0, 1 − ρ), scaled by (1 − F) |

Lobe selection probabilities are: specular p_s = clamp(2F, 0.08, 0.5), with the rest split between reflection and transmission in proportion to the luminance of ρ and τ.

The sheet is two-sided:

- Light weights take the larger of the front and back cosines.
- NEE accepts lights behind the leaf. Their shadow ray starts on the back face, which is the "back-lit" path in sunSky, HDRI, haze and fog NEE.
- A sampled transmission ray continues from the back of the sheet.
- A leak check stops a ray that ends up on the wrong side of the geometric normal.
- Emitter MIS remembers that the previous bounce was a leaf.

Per-leaf variation comes from `leafVar` ∈ [0, 1]:

- **Key.** Mesh triangles carry a 16-bit connected-component key, packed into the upper half of the triangle's surface word. It is computed with union-find over vertex indices when the mesh loads.
- **Variation.** The key is hashed into ±12% value, a shift between lime and emerald, and about 2% dry olive-tan leaves, which also transmit half as much.
- **Consistency.** The CleverLang and Metal paths use the same hash constants.

`Mesh(part = ...)` splits one GLB by glTF material name:

- `part = "x"` keeps materials whose name contains `x`.
- `part = "!x"` keeps everything else.
- A leading `*` anchors the match to the end of the name, so `*-leaf` matches names that end in `-leaf`.
- An empty selection warns and keeps one degenerate triangle.

This is how a tree asset gets Foliage on its leaves and keeps PBR on its bark.

## Energy (tools/test_foliage.py, white furnace)

The test uses a uniform white sky, 256 spp and 16 bounces. Each panel is facing the camera, and the numbers are mean 8-bit values.

| Panel | Value |
|---|---|
| White Lambert | 186.0 |
| Leaf ρ 0.5, τ 0.5 | 186.4 (+0.2%: the cuticle only redistributes) |
| Leaf asking for ρ 0.9 and τ 1.8 (clamped to 0.1) | 186.4 (no gain) |
| Leaf ρ 0.3, τ 0.3 vs Lambert 0.6 | 154.0 vs 152.0 |
| Leaf ρ 0.3, τ 0 | 108.3 (transmission is real added energy, not a tint) |

The same script also checks:

- mesh-part selection: all, contains, inverted, suffix, and empty with a warning;
- one asset split into bark and leaf parts, giving two BLASes;
- lint acceptance;
- the DSL emitting `leaf ... trans ... transtint ... leafvar`.

Result: **ALL PASS**.

## Regression (zero breakage on non-foliage scenes)

Each scene was rendered at 640×360, 4 spp, no denoiser, and compared byte for byte with a pristine v1.1.0 build.

| Scene | Result |
|---|---|
| cleverfx_studio | identical |
| kinetic_vault | identical |
| mesh_showcase | identical |
| waterpark_pov | identical |
| kinetic_vault, `--wavefront` | identical |
| waterpark_pov_v2 | 32–64 bytes differ |
| optics_showcase | 32 bytes differ |

The two scenes with differences are the same as v1.1.0's own run-to-run variation: two v1.1.0 runs also differ by 32 bytes, from atomics in the optics path.

The other checks:

- `./cleverfx check` passes on every example.
- `tools/test_mcp.py` passes.
- The geometry unit tests and the OBJ round-trip self-test pass.

## Storeylab DLF Camellias balcony close-up

The settings were 1920×1080, 128 spp, OIDN high, film grade, and the same camera, sun and assets as `storeylab-studio/out/storeylab_balcony_closeup.png`. All runs were taken back to back on the busy GPU.

| Variant | Instances / BLASes | Render |
|---|---|---|
| BEFORE: v1.1.0 materials, plastic-tinted leaves | 664 / 82 | 3.08 s |
| Mesh split only: bark and leaf parts, both PBR | 1312 / 148 | 2.81 s |
| AFTER: leaf parts on Foliage | 1312 / 148 | 3.14 s |

The thin-sheet BSDF costs about 12% over the identically split scene and adds about 2% to the original frame. Splitting doubles the number of BLASes, which mostly adds load time (about 2.5 s more wall time), not trace time. The ~9.7 s seen in an earlier run was GPU contention.

What changed in the picture:

- Leaves that were near-black silhouettes now transmit sunlight and skylight.
- The ferny palms and shrubs read as living yellow-green.
- Depth between front and back leaves is kept.
- The facade is unchanged.

The output is `out/v2_storeylab_balcony_living_leaves.png`, with a side-by-side in `out/v2_storeylab_before_after.png`.

**Calibration.** The storeylab leaf textures are very dark, around 0.04–0.10 linear green. Foliage `col = 1.8` multiplies them up to measured leaf reflectance of about 0.11–0.13 at 550 nm. `translucency 0.9` matches the measured T/R ratio of fresh broadleaves, and `transTint (0.95, 1, 0.45)` absorbs blue.

A first attempt set τ to translucency × hue directly. That flattened and over-brightened the canopy, and turned whole sprays amber.

**The edit to the scene,** applied to a copy of the storeylab package under `out/storeylab/after`. The storeylab repo itself was not touched.

```
val leaf = foliage(Foliage(col = v3(1.8f32, 1.8f32, 1.8f32), rough = 0.55f32, ior = 1.48f32,
  translucency = 0.9f32, transTint = v3(0.95f32, 1.0f32, 0.45f32), leafVar = 0.6f32))
// tree(m, leaf): mesh(Mesh(..., part = "!*-leaf", mat = m)); mesh(Mesh(..., part = "*-leaf", mat = leaf))
```

## Hero: examples/botanical_hero

The branch is generated entirely in CleverLang:

- 14 side shoots on a tapered, curving limb, plus 110 shoots in a defocused shrub behind it.
- Every blade is its own 14×8 curved sheet: elliptic-lanceolate outline, midrib V-fold, margin roll, droop and twist. It is oriented toward the sun with per-leaf jitter, and has a swept midrib and a petiole.
- 476k triangles in total.

The light is a golden-hour sunSky about 17° above the horizon behind the branch, just outside the frame. The camera is a 55 mm lens at f/2.8, 1.3 m away. At 1080p, 128 spp and OIDN high the render takes 3.9 s.

The result is `out/v2_foliage_closeup_hero.png`:

- Leaves glow emerald-chartreuse where the sun comes through.
- Leaves seen from the lit side are darker and olive.
- Edge-on blades catch sharp cuticle glints.
- Midribs and twigs read dark against the glow, and the shrub behind falls into bokeh.

## Limitations

- **Variation is per spray on storeylab.** Variation is keyed per connected component. The storeylab GLBs weld whole sprays together, so variation there is per spray rather than per leaf. Procedural leaves such as the hero's are one component each.
- **Few specular glints on storeylab.** The sun there is low and behind the camera, so the shot is mostly front-lit and shows few glints. That comes from the scene's lighting, not from the material.
- **No texture-driven translucency.** Leaf textures have no thickness or translucency map, so translucency is a scalar per material.
- **The wavefront integrator's MIS for leaves is approximate.** Both kernels it uses are correct one-sample estimators, but the wavefront kernel doesn't apply the back-face MIS weight. The optics and megakernel paths are exact.
- **The hero is procedural.** The `clever-foliage` package suggested in the brief does not exist in `clever-world`. Its leaves have no colour texture, so they read slightly clean or CG at full size.
