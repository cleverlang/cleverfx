# CleverFX nature library

Use `import cleverfx.*` and `import cleverfx.lib.nature.*` in a scene package alongside `import std.*`. For a single family, replace the second import with `import cleverfx.lib.nature.trees.*`, for example. The five subdirectories re-export the corresponding public functions. The root CleverFX module stays unchanged.

```clvr
// Inside runScene(out), with a camera already set
mistyDawnSky(this)
riverValley(this, Vec3())
mountainStream(this, Vec3())
val x = riverCourse(2.0f32) + 3.6f32
pineTree(this, v3(x, 2.0f32, valleyHeight(x, 2.0f32)), seed = 29u32, scale = 0.72f32)
```

## Conventions

- Geometry functions take `(s: &mut Scene, pos: Vec3, seed: U32, scale: F32 = 1, lod: U32 = 0)` followed by any options below. They append geometry and materials to the scene and return `Unit`. Pass `this` for the scene inside `runScene`. Only the scene and position are required.
- The five lighting presets omit `pos`. Choose one preset. Its positive scale multiplies exposure. Azimuth is in radians from +X toward +Y with a small seeded offset. LOD 2 disables background cloud noise or reduces the star count.
- Local units are metres with +Z up. Positive uniform scale applies to local distances. LOD 0 is for close views, 1 for the middle distance, and 2 or above for background geometry. Keep the seed fixed to preserve the major growth axes and terrain features.
- Tables give seed defaults and extra arguments in declaration order. Counts are `U32`, other options are `F32`. Time selects the wave phase in seconds when constructing a mesh.

### Trees

| Function | Seed | Extra arguments | Geometry |
|---|---:|---|---|
| `pineTree` | 5 | | Thirteen tiers of swept branches and paired needle sprays |
| `oakTree` | 13 | | Spreading limbs with burls, surface roots and layered foliage |
| `mapleTree` | 37 | | Forked limbs with palmate crimson and amber leaves |
| `sakuraTree` | 41 | | Drooping racemes with five-petal blossoms |
| `fallenPetals` | 87 | `radius = 3` | Notched petals for still water or level ground |
| `palmTree` | 25 | | Ringed leaning stem and arched fronds with paired leaflets |
| `bambooStalk` | 44 | | Seventeen internodes with collars and lance leaves |
| `bambooGrove` | 42 | `count = 15, radius = 1.9` | Stalks batched into three material meshes |
| `banyanTree` | 53 | | Wide canopy on aerial prop roots |
| `willowTree` | 62 | | Pendant stems with alternating narrow blades |
| `birchTree` | 71 | | White bark with short lenticel bands and yellow-green foliage |
| `bonsaiTree` | 31 | | Windswept double bend, moss cushion and glazed oval tray |

### Foliage

| Function | Seed | Extra arguments | Placement |
|---|---:|---|---|
| `grassPatch` | 14 | `wind = 0.28` | Curved blades lean toward +X for positive wind |
| `fernClump` | 51 | | Paired pinnae along curved fronds |
| `wildflowerCluster` | 90 | | Ivory flowers with raised pollen centres |
| `lotusPad` | 6 | | Scalloped, veined disc at the waterline |
| `lotusFlower` | 92 | | Cupped flower on a partially submerged stem |
| `ivyVine` | 19 | `length = 2.4` | Grows downward from the attachment point |
| `mossCarpet` | 32 | | Low, irregular cushions over a unit disc |
| `fallenLeaves` | 64 | `radius = 3` | Mixed maple and gold leaf litter on a level disc |

`scatterOnHeight(pos: Vec3, seed: U32, count: U32, radius: F32, spacing: F32, height: (F32, F32) -> F32): Buf<Vec3>` accepts candidates in a disc with minimum XY spacing. The callback takes world X and Y. Its result is added to `pos.z`. The function tries up to 24 times the requested count and may return fewer points on crowded sites.

### Terrain

| Function | Seed | Extra arguments | Geometry |
|---|---:|---|---|
| `alpineMountain` | 83 | `snowline = 10` | Six weighted ridge octaves, slope-sensitive snow |
| `canyonCliff` | 29 | | Eroded mesa with seventeen sediment beds |
| `sandDunes` | 57 | | Swept barchan horns, slip faces and wind ripples |
| `terracedHills` | 38 | | Green benches and exposed soil risers |
| `riverValley` | 7 | | 48 m square with grassy slopes and a gravel channel |
| `rockOutcrop` | 16 | | Faceted stone with a skirt of scree |
| `boulderField` | 46 | `count = 16, radius = 4` | Scattered outcrops and loose chips |

`riverCourse(y: F32, seed: U32 = 7): F32` returns the local centreline X. `valleyHeight(x: F32, y: F32, seed: U32 = 7): F32` returns the continuous local ground height. A coarse mesh approximates that surface between samples. Match position, scale and seed on the valley and stream.

### Sky and weather

| Function | Seed | Extra arguments | Effect |
|---|---:|---|---|
| `goldenHourSky` | 11 | `azimuth = 0.86` | Amber sun and warm haze |
| `alpineNoonSky` | 21 | `azimuth = 3.8` | High clear sun with blue distance haze |
| `mistyDawnSky` | 41 | `azimuth = 2.45, density = 0.025` | Low sun with height-dependent mist |
| `twilightNeonSky` | 17 | `azimuth = 1.33` | Pink sunset and violet haze |
| `moonlitNightSky` | 37 | `azimuth = 1.8` | Cool lunar disc and seeded star hemisphere |
| `cumulusCloudDeck` | 67 | `count = 5` | Layered procedural volume puffs centred on the supplied position |
| `rainCurtain` | 22 | `wind = 0.18` | Slanted refractive streaks in a 14 × 8 × 7 m region |
| `snowFlurry` | 23 | | Six-point flakes in the same region |

### Water

| Function | Seed | Extra arguments | Geometry |
|---|---:|---|---|
| `calmLake` | 35 | `radius = 17` | Broad shallow waves on an irregular oval |
| `rippledPond` | 12 | `time = 0` | Six interfering circular wave packets |
| `mountainStream` | 7 | `time = 0` | 48 m winding ribbon with downstream flow |
| `puddleSheet` | 18 | | Uneven thin pool for placement just above a surface |
| `oceanSwell` | 55 | `time = 0, wind = -1.3` | Five Gerstner components, crest foam and a widening grid toward +Y |

Water surfaces are open meshes. Model the bed under transparent water and overlap the banks with the perimeter. The courtyard and coast show both techniques.

## Verification receipts

Verified on 2026-12-22 on `feat/astra-lib-nature` at scene commit `e994c2b`, based on `6591862`. The compiler was `/Users/betterclever/projects/clever/worktrees/clvr-gpu-rt-04/.lake/build/bin/clever`. The reference launcher was `/Users/betterclever/projects/clever/cleverfx/cleverfx`.

`$CLEVER_BIN check` passed separately for all 16 sources. The numbers below are the function counts reported by the compiler. Each check also reported 78 laws. `$CLEVER_BIN fmt --check` passed on the same set.

| Library source | Functions | Submodule exports.clvr |
|---|---:|---:|
| growth.clvr | 944 | Internal helpers only |
| trees.clvr | 964 | 343 |
| foliage.clvr | 953 | 343 |
| terrain.clvr | 949 | 343 |
| sky.clvr | 943 | 343 |
| water.clvr | 941 | 343 |

The four packages under `examples/lib_nature_showcase/` each passed strict lint, both framing queries, sandboxed compilation and a one-frame render through `cleverfx-live`. Each image is a 1280 × 720 RGB PNG with 32 samples per pixel. All four strict image reports returned `ok=true` with empty issue lists. All four lint reports had zero camera failures, contacts and overlaps.

| Package and frame stem | Checked functions | Primitives | Mean luminance | Clipped pixels |
|---|---:|---:|---:|---:|
| `sakura_courtyard` | 988 main, 929 garden | 150 | 0.470 | 0% |
| `alpine_pine_valley` | 969 | 227 | 0.476 | 0% |
| `autumn_maple_grove` | 967 | 135 | 0.438 | 0% |
| `coastal_dunes_oasis` | 959 | 27 | 0.678 | 0.646% |

The coast includes the bright solar disc. Visual inspection also confirmed the three koi, drooping blossoms, both needle and branch geometry, the autumn leaf bed and the separation of the palm fronds from the sun.

The local verification directory is `/tmp/cfx_lib_nature_verify/`. Each package has a matching `.png`, `.lint`, `.bounds` and `.log` file there. The compiler transcript is `check.log`. These temporary files are outside the repository.

To reproduce a frame, set `SCENE` to the package directory and `PNG` to the desired absolute output path. Run the following commands with the reference launcher on the path.

```text
"$CLEVER_BIN" check "$SCENE/src/main.clvr"
cleverfx lint "$SCENE" --strict
cleverfx ask "$SCENE" "bounds all" "screen all"
cleverfx render "$SCENE" --w 1280 --h 720 --frames 1 --spp 32 --grade none --strict --out "$PNG"
```
