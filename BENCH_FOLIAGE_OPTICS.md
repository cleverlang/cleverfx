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

The test uses a uniform white environment, 256 spp and 16 bounces. Each panel is facing the camera, and the numbers are mean 8-bit values.

The furnace runs once on each integrator path:

- **Megakernel:** the default path with a uniform white sky.
- **Wavefront:** `--wavefront`, which reports `rt=wavefront HW-RT`. On this scene it reproduces the megakernel image bit for bit.
- **Optics megakernel:** a 64×32 uniform white HDRI, which forces `trace_optics`. White reads 186.4, ρ .3 + τ .3 reads 154.1, and every check passes.

The table shows the megakernel run.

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
| waterpark_pov_v2 | 32 or 64 pixels differ (one channel each) |
| optics_showcase | 32 pixels differ |

These differences look exactly like v1.1.0's own run-to-run variation. Two pristine v1.1.0 runs of waterpark_pov_v2 also differ in 32 isolated pixels, with the same maximum difference of 219. These are single-sample fireflies that land on a different pixel each run, because work scheduling in the optics path is nondeterministic. Every other pixel is byte-identical. The optics_showcase row was re-run on the final build.

The other checks:

- `./cleverfx check` passes on every example.
- `tools/test_mcp.py` passes.
- The geometry unit tests and the OBJ round-trip self-test pass.

## Storeylab DLF Camellias balcony close-up

The settings were 1920×1080, 128 spp, OIDN high, film grade, and the same camera, sun and assets as `storeylab-studio/out/storeylab_balcony_closeup.png`. Our BEFORE render reproduces that reference in framing and look. All runs were taken back to back on the busy GPU, and each is a single run.

| Variant | Instances / BLASes | Render |
|---|---|---|
| BEFORE: v1.1.0 materials, plastic-tinted leaves | 664 / 82 | 3.08 s |
| Mesh split only: bark and leaf parts, both PBR | 1312 / 148 | 2.81 s |
| AFTER: leaf parts on Foliage | 1312 / 148 | 3.14 s |

The final deliverable re-render took 3.47 s. With the GPU at 100% from other agents, run-to-run spread is around ±10%, so the Foliage cost is within noise of the original frame: no measurable trace-time penalty. Splitting doubles the number of BLASes, which adds about 2.5 s of load and wall time. An earlier 9.7 s reading came under heavier contention and is not representative.

What changed in the picture:

- Leaves that were near-black silhouettes now transmit sunlight and skylight.
- The ferny palms and shrubs read as living yellow-green.
- Depth between front and back leaves is kept.
- The facade is unchanged.

The output is `out/v2_storeylab_balcony_living_leaves.png`, re-rendered on the final build. `out/v2_storeylab_before_after.png` puts it beside the reference `storeylab-studio/out/storeylab_balcony_closeup.png`.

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

- 14 side shoots on a smoothly tapered, curving limb, plus 110 shoots in a defocused shrub behind it. Each branch is a parallel-transported tube whose radius eases from base to tip.
- Every blade is its own 14×8 curved sheet: elliptic-lanceolate outline, midrib V-fold, margin roll, droop and twist. It is oriented toward the sun with per-leaf jitter, and has a swept midrib and a petiole.
- 468k triangles in total.

The light is a golden-hour sunSky about 17° above the horizon behind the branch, just outside the frame. The camera is a 55 mm lens at f/2.8, 1.3 m away. At 1080p, 128 spp and OIDN high the render takes 1.3–3.9 s, depending on GPU contention.

The result is `out/v2_foliage_closeup_hero.png`:

- Leaves glow emerald-chartreuse where the sun comes through.
- Leaves seen from the lit side are darker and olive.
- Edge-on blades catch sharp cuticle glints.
- Midribs and twigs read dark against the glow, and the shrub behind falls into bokeh.

## Deliberate deviations from the brief

- **Value variation is ±12% and dry leaves are about 2%,** against the brief's ±10% and about 3%. At `leafVar = 1` that gives these figures. At the storeylab setting of 0.6 it gives about ±7% and about 1.2%. On storeylab, variation applies per welded spray, so 3% dry turned whole sprays amber. 2% olive-tan reads as natural.
- **The storeylab cuticle has `rough = 0.55`,** against the brief's 0.24–0.35. Those textured leaves are front-lit by a low sun behind the camera, and 0.3 gave plastic-looking sheen across every spray. The hero keeps 0.30. The material default is also 0.30.

## Limitations

- **Variation is per spray on storeylab.** Variation is keyed per connected component. The storeylab GLBs weld whole sprays together, so variation there is per spray rather than per leaf. Procedural leaves such as the hero's are one component each.
- **Few specular glints on storeylab.** The sun there is low and behind the camera, so the shot is mostly front-lit and shows few glints. That comes from the scene's lighting, not from the material.
- **No texture-driven translucency.** Leaf textures have no thickness or translucency map, so translucency is a scalar per material.
- **The wavefront integrator's MIS for leaves is approximate.** Both kernels it uses are correct one-sample estimators, but the wavefront kernel doesn't apply the back-face MIS weight. The optics and megakernel paths are exact.
- **Hero artefacts.**
  - Edge-on blades facing the sun clip to white along their cuticle: grazing Fresnel on a sun-facing sheet is legitimately very bright, but the film grade clips it.
  - Midribs read as fine dark lines, because the camera sees the leaves' undersides against the light.
  - The defocused sunlit lawn makes a warm band along the bottom.
- **The hero is procedural.** The `clever-foliage` package suggested in the brief does not exist in `clever-world`. Its leaves have no colour texture, so they read slightly clean or CG at full size.
