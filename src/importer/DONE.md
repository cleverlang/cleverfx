# Native scene importer

The executable is `src/importer/build/blendimport`. It reads data through CleverLang's file capability and never starts Blender, a script interpreter or a subprocess. The old import command remains unchanged. Its owner can connect this executable as described below.

## Build and integration

From the CleverFX repository root, with the requested Clever 0.4.0 toolchain, run

```text
$CLEVER_BIN build src/importer --target exe --release
src/importer/build/blendimport shots/a.blend imported/a --animate
src/importer/build/blendimport shots/a.blend imported/still --frame 12
```

Pass arguments directly as an argument vector. Input and output names are relative to the native process's `CLEVER_ROOT`, which defaults to its current directory. Set that root to the common parent of the selected files and destination. Pass `--cleverfx /absolute/path/to/cleverfx` when the file root differs from the CleverFX checkout. This path goes into the generated manifest. Without the option, the dependency points from the output directory back to the file root.

The process returns zero and writes one JSON object to stdout on success. It contains `objects` (emitted mesh placements), `meshes` (distinct geometry assets), `lamps`, `materials`, `strands`, `flags` and `lost`. Forward diagnostics from stderr and treat nonzero status as failure. Do not silently run a fallback importer. The output contains `clever.toml`, `src/main.clvr` and `assets/`. Scene packages use `runScene` and can be built with `$CLEVER_BIN build DIR --target exe --release --no-lock`. Running that program emits scene IR and the optional frame stream.

* The default is the saved frame. `--frame N` selects a Blender frame. `--animate` samples the inclusive scene range at the nearest integral frame rate. The adapter also accepts `--animate 1`.
* Existing source, manifest or colliding assets require `--force`. The importer does not delete unrelated files. Writes are sequential, so a failed write can leave a partial package.
* `--bake PIXELS` is accepted for compatibility. No procedural image baking occurs. The report explicitly records the limitation.
* For an in-process adapter, the package entry points are `openBlend(fs,file)`, `convert(blend,animate,at)` and `save(fs,dir,dep,output,force)`. The executable interface was tested.

## Data and playback

`blend_sdna.clvr` reads old 12-byte and extended 17-byte version-01 headers, 20/24/32-byte block headers, NAME/TYPE/TLEN/STRC, pointer arrays, embedded records and lists. Addresses refer to offsets in the decoded bytes. Reused temporary addresses resolve to the first following definition when available. Input and expanded data are limited to 1 GiB each. The gzip reader handles one member and checks CRC and size. The Zstandard reader handles concatenated frames and skippable seek tables. Its decoder files come from clever-zstd commit `1f6b92bf46307b6d26c9663287b5189ef83538cd` under the included [license](vendor/zstd/LICENSE). The vendor change in `xxhash64.clvr` omits test-only inverse laws. No encoder is needed.

`blend_extract.clvr` resolves the active scene, legacy bases, collection members and instances, object parents, action slots, FCurves and Bézier handles. `geometry.clvr` handles MVert, MFace, MLoop/MPoly, CustomData and AttributeStorage. GLBs use glTF's Y-up convention and preserve corner UV seams, normals and material partitions. `deform.clvr` writes relative shape keys and linear bone skinning to CFXD0001 takes. The per-asset deformation limit is 512 MiB. Bone parents use the pose and the bone's head-to-tail factor.

`shading.clvr` follows material output links, identifies Principled, diffuse, glossy, glass, transparent, emission, layer weight, shader mixes and image inputs, and extracts packed data. The mapping to CleverFX surfaces is approximate. `emit_clvr.clvr` builds editable statements, constants, compact tracks, render flags and diagnostics. The [object flags](https://raw.githubusercontent.com/blender/blender/main/source/blender/makesdna/DNA_object_types.h) and [SDNA rename table](https://raw.githubusercontent.com/blender/blender/main/source/blender/makesdna/intern/dna_rename_defs.h) explain the serialized `restrictflag` field. Lamp conversion uses Blender's [light definitions](https://raw.githubusercontent.com/blender/blender/main/source/blender/makesdna/DNA_light_types.h). Material and camera flags follow the [node](https://raw.githubusercontent.com/blender/blender/main/source/blender/makesdna/DNA_node_types.h) and [camera](https://raw.githubusercontent.com/blender/blender/main/source/blender/makesdna/DNA_camera_types.h) definitions.

* `Cam.orthoScale` is horizontal world span. Zero keeps perspective. The static camera and frame camera use `ortho`, `clipstart` and `clipend`. The renderer owner must verify or implement consumption of these fields. No renderer changes or GPU validation were made here.
* `playLight(obj, keys, t)` uses rows of seconds and linear radiance RGB. `playMaterial` uses seconds, RGB, roughness and optional emission RGB. Both use the existing per-primitive Pose stream.
* The stream uses seconds from zero, with time computed as frame index divided by fps. Frame 11 at 24 fps emits `0.458333343`. Keys use a binary upper bound and hold the last row. Plain imported `.cfxdeform?deform=1` paths now default to `&loop=0`. Explicit loop settings are preserved.
* `hair.clvr` reads saved ParticleData and HairKey coordinates, interpolates diameters with the shape setting and halves them for OBJ radii. When only settings are saved it samples the surface deterministically. This approximates distribution, length and orientation. The two local hair fixtures contain no cached particles. They validate the fallback only. A surface material on hair is retained unless the file specifies a hair shader.

## Verification receipts

Verified on 2026-12-22 with `CLEVER_BIN=/Users/betterclever/projects/clever/worktrees/clvr-gpu-rt-04/.lake/build/bin/clever`, on branch `feat/astra-native-blend` from `6591862`.

| Check | Result |
| --- | --- |
| `$CLEVER_BIN check src/importer/main.clvr` | Passed, 920 functions and 90 laws recognized |
| `$CLEVER_BIN build src/importer --target exe --release` | Passed with the committed dependency lock |
| `src/importer/build/blendimport --test` | Passed both endiannesses and pointer widths, all truncated fixture prefixes, pointer identity, gzip and Zstandard payloads, damaged gzip CRC, interpolation, USDA to GLB and embedded glTF round trip |
| `$CLEVER_BIN build src/importer/scene_test --target exe --release --no-lock` and `src/importer/scene_test/build/scene_test` | Passed static orthographic IR, non-looping deform path, frame 11 radiance and roughness |
| `blendimport --test-real DIR` | Passed tfilm, five lamp cases, rig and packed PNG checks, plus in-memory animation and camera variants of anim.blend |
| Import twice without `--force` | Second call returned 1 with a diagnostic naming the switch |
| Ownership, source and dependency scans | Only importer files and the three authorized scene/type files differ. No prohibited code or source extensions. |

The local test directory was `/private/tmp/claude-501/s/284228202929/scratchpad/blend`. With `CLEVER_ROOT` set to that directory's parent, pass `blend` for DIR. The external fixtures are not redistributed. The real suite checks the 12-frame camera path, interior and endpoint object samples, 974 static GLB triangles via CleverFX's loader, 1,280 deforming triangles, maximum local height changing from 0.5 to 1.0, 800 strands and radii 0.01 to 0.005. It checks the 36-frame skinned body's bounds and 2,992 triangles, the hand prop's endpoints, lamp power or cone values, and the 2,339-byte packed PNG. For the animation variants the tests change a private copy of anim.blend's decoded bytes to retarget curves to light energy and material color and select orthographic projection.

These actual imports were built in release mode and their generated scene executables ran successfully. Counts are emitted placements and exclude analytic lamps.

| Input | Result |
| --- | --- |
| 5.3 Zstandard tfilm | 5 placements, 800 strands, 12 frames at 24 fps. A separate frame-12 still matched camera and mover endpoints |
| 5.3 rig and anim | 3 placements plus one lamp over 36 frames, and 6 placements plus one lamp over 48 frames |
| 5.3 fur, table and l_spot | 3,000 parent strands, 20 table placements with four lights, and a spot with a 0.45 radian half-cone |
| 2.77 gzip bmw27_cpu | 45 placements |
| 2.79 uncompressed classroom | 188 placements sharing 90 geometry assets, four lamps |

### Last-frame investigation

The original scene callback already used seconds. An inclusive 12-frame shot ends at 11/24 seconds. I found no evidence for rescaling by 12 or 11. I aligned timestamp precision with the emitted keys and made deformation playback non-looping to keep the final shape.

`blendimport --compare-film DIR` measured existing paired PFM dumps in the same directory. The archived tfilm and tfilm2 sources differ only in the material assigned to the fur. Both already specify non-looping deformation. Symmetric 16-pixel block p90 changed from 23.07% with a substituted hair material to 5.59% with the authored surface. The relative luminance-style block metric used by the legacy import test gave 26.08% and 5.44%. These are archived comparisons. The original 23.7% figure was not reproduced exactly, and a new GPU render of the native output has not been measured.

## Limits

* The real files cover 2.77, 2.79 and 5.3. Intermediate versions, 32-bit and big-endian production files remain unverified. The parser handles serialized layouts without Blender's version migration or dependency graph.
* Fan triangulation can differ on concave faces. Normals are reconstructed when needed. Shear, arbitrary constraints, general modifier stacks, simulation, NLA, drivers, complex groups, procedural shaders, child hairs and arbitrary external textures are not evaluated. Unsupported nodes and common approximations are listed in `lost`. No claim of exact Cycles equivalence is made.
* Fluid and smoke domains preserve cache metadata and grid references. OpenVDB input preserves the file and an annotated volume reference. A sparse-to-dense conversion is still needed for rendering. CFXV0001 inputs are validated and emitted as volumes.
* The interchange adapter supports GLB and single-buffer glTF using an embedded base64 buffer or adjacent binary file, and explicit local mesh arrays in ASCII OpenUSD. USD composition, crate files and transform stacks are outside that subset.
