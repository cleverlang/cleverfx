# CleverFX material, studio and motion libraries

Verified on 2026-12-22 in `feat/astra-lib-materials` from `6591862`. All scene sources and tests use safe CleverLang. The repository changes are confined to the three library directories and `examples/lib_studio_showcase`. The renderer outputs stay in `/tmp/cfx_lib_materials_verify/`.

## Imports

Add the desired library alongside the usual `import cleverfx.*`.

```clvr
import cleverfx.lib.materials.*
import cleverfx.lib.studio.*
import cleverfx.lib.motion.*
```

For example, inside a scene builder, call `productCyclorama()`, then `val gold = gold24k()` and `sphere(Sphere(c = v3(0.0f32, 0.0f32, 0.5f32), mat = gold))`. Each preset registers a new material in that scene. Reuse the handle for repeated geometry.

## Material catalog (70)

`materialCatalog()` returns a buffer of `MaterialInfo` records with `name`, `family` and `shader`. For a dynamic selection, `materialSwatch(scene, "gold24k")` returns a nullable material. Exact names are case sensitive. A miss returns null and leaves the scene unchanged.

Colours are linear RGB. Optical settings use refractive index, Abbe number, absorption per metre and film thickness in nanometres. Use closed solids for refraction. The flint preset uses the renderer's high-dispersion studio reference of 1.72 and 20. The finishes are look-development approximations. Grain, aggregate, weave, oxidation and sheen use procedural shading, with no measured texture scans or laboratory verification. Apply `chestnutHair` to strands and `laurelLeaf` to thin sheets.

### `metals.clvr` (14)

`titaniumBrushed`, `anodizedAluminumSilver`, `anodizedAluminumBlack`, `gold24k`, `roseGold`, `copperPolished`, `copperPatina`, `bronzeAged`, `chromeMirror`, `gunmetalSatin`, `stainlessBrushed`, `brassMachined`, `iridiumDark`, `platinumPolished`

### `glass.clvr` (12)

`crownGlass`, `flintDispersionGlass`, `sapphireCrystal`, `diamondOptical`, `frostedGlass`, `smokedGlass`, `amberBottleGlass`, `emeraldCrystal`, `dichroicGlass`, `iceClear`, `waterClear`, `acrylicClear`

### `stone_ceramic.clvr` (13)

`carraraMarble`, `neroMarquinaMarble`, `terrazzoWarm`, `rawConcrete`, `architecturalConcrete`, `terracottaMatte`, `obsidianVolcanic`, `porcelainGlazed`, `matteCeramicWhite`, `jadeSubsurface`, `alabasterGlow`, `sandstoneWarm`, `basaltDark`

### `fabrics_organics.clvr` (18)

`silkSheer`, `velvetCrimson`, `velvetEmerald`, `denimIndigo`, `linenWarm`, `woolFelt`, `carbonFiberWeave`, `leatherBlackMatte`, `leatherCognac`, `walnutOiled`, `hinokiCedar`, `charredWood`, `bambooNatural`, `waxCandle`, `rubberMatte`, `siliconeSoft`, `chestnutHair`, `laurelLeaf`

### `coatings_emissive.clvr` (13)

`carPaintCrimson`, `carPaintMidnight`, `carPaintPearlWhite`, `carPaintStealthMatte`, `carPaintBritishGreen`, `neonCyan`, `neonCrimson`, `neonAmber`, `warmTungsten`, `coolDaylightPanel`, `oledScreen`, `lavaEmissive`, `laserBeam`

## Studio rigs (12)

World units are metres with +Z up. Frame the stage from −Y. Call the rig once before animation. Most rigs accept an optional aim point. Keep floor and environment ownership in mind when combining them.

| Scene method | Composition |
| --- | --- |
| `studioThreePoint` | Warm key, cool fill and high rim on a continuous curved sweep |
| `rembrandtDramatic` | Elevated diagonal key with low cool bounce |
| `productCyclorama` | White sweep with strip reflections, fill and a wall wash |
| `appleKeynotePedestal` | Obsidian and satin metal pedestal, top at 0.32 m, rim blade and overhead spot |
| `goldenHourBacklit` | Warm low sun, sky fill and height-dependent haze |
| `neonRainNoir` | Reflective concrete, split cyan and red bars, spot pools and haze |
| `architecturalDaylight` | Directional sun and a large window fill for an interior |
| `museumGallery` | Twin narrow spots above a matte plinth with top at 0.90 m |
| `darkChromeRim` | Twin vertical blades against black. Pass `blackout = false` to retain an existing sky |
| `overcastSoftbox` | Broad overhead source and side bounce under a neutral sky |
| `sunsetSilhouette` | Visible warm horizon strip beyond dark basalt |
| `prismOpticsBench` | Black velvet, a 30 mm slit and a 750 mm channel aimed along +X at y = −0.02 m |

For custom stages, `studioBank` takes full width and height, `studioSpotPool` takes a cone half-angle in radians, and `studioCove` takes a material.

## Motion

- `easeOutExpo`, `easeInOutCubic`, `springEase` and `whipCurve` take normalized progress. The cubic comes from the public math import. `beatSnap` returns a beat count and `stepPulse` returns a decaying accent. Both take seconds and BPM.
- `orbitCam`, `dollyZoomCam`, `whipPanCam`, `craneSweepCam`, `heroRevealCam` and `macroDriftCam` return a camera. Use radians for arcs, millimetres for lenses and normalized shot progress. `handheldMicroShake` takes elapsed seconds. `rackFocus` interpolates between world points.
- `turntablePose` accepts the part's rest offset from the spindle. Apply it with `set` after the frame's camera call.
- In `canvas2d`, call `titleCard`, `specBadge`, `beatSlamHeadline` or `lowerThird` with seconds since the cue. The artboard is 1920 × 1080, origin bottom left. Display text uses Sora and technical text uses JetBrains Mono. `raisedTitle` creates a bevelled 3D mesh once and returns its animation handle.

## Check and build receipts

Compiler `/Users/betterclever/projects/clever/worktrees/clvr-gpu-rt-04/.lake/build/bin/clever`. All 14 invocations of `$CLEVER_BIN check FILE` passed. The individual results are in `checks.log` under the verification directory.

| Scope | Files passing |
| --- | ---: |
| Materials including facade | 6/6 |
| Studio | 1/1 |
| Motion and typography | 2/2 |
| Showcase entry points | 4/4 |
| Runtime check entry point | 1/1 |

Built the four scene programs and the additional `checks` package using `$CLEVER_BIN c FILE --exe --backend natir -o PROGRAM`. The check executable exited 0. It exercises all 70 unique names and a lookup miss, builds all 12 stages, and checks easing, focus, dolly framing, spindle motion and type generation.

## Live render receipts

Ran each native scene program, prepared its output with the canonical `cleverfx-cli prepare`, then used `/Users/betterclever/projects/clever/cleverfx/out/cleverfx-live --serve` with the canonical scene packer and shader directory. Each load and frame request returned `ok=true`. The renderer wrote PPM stills, converted losslessly to PNG. All listed stills use AgX at 1280 × 720. Each scene subdirectory contains its prepared scene, geometry and `renderN.log` results.

| Scene under `examples/lib_studio_showcase/` | Frames | Samples/pixel | Objects / lights | Selected PNG and SHA-256 prefix |
| --- | --- | ---: | --- | --- |
| `material_vault` | 0 | 48 | 86 / 5 | `material_vault.png` · `8639ffc1fc281b54` |
| `flagship_turntable` | 0, 65, 119 | 48 | 69 / 4 | `flagship_turntable65.png` · `5db73e4776caa2b9` |
| `prism_dispersion_lab` | 0 | 128 | 82 / 5 | `prism_dispersion_lab.png` · `979fcec6f65eef41` |
| `neon_noir_stage` | 0 | 96 | 76 / 9 | `neon_noir_stage.png` · `9b91ea4a0336f77a` |

The vault arranges 15 spheres and five glass prisms under overcast fill and rim blades. The flagship rotates a sapphire-faced studio controller with kinetic type. The prism casts a visible spectrum onto a graduated card next to a faceted diamond and gold mount. The noir stage places a brushed chrome ribbon microphone in front of pleated crimson velvet with fog and wet reflections. The noir still uses exposure 0.78, all others 1.0.

Also rendered `flagship_turntable/turntable.mp4` at 960 × 540 and 24 samples/pixel. The live renderer reported 120 frames. A full decode passed and the probe confirmed H.264, 24 fps and 5.0 seconds. SHA-256 prefix `9ef466ebd6c73f7b`.
