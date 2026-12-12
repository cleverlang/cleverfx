# Seeded neem

The generator lives in `src/modeling/botany/neem.clvr`. It returns two native CleverFX meshes in Z-up metres, rooted at the origin. The scene assigns rough bark and a transmitting thin-sheet foliage material to these meshes.

```clvr
import cleverfx.*
import cleverfx.modeling.botany.*

// In runScene(out) { ... } with wood and leaf material handles
val tree = neem(seed=73u32,level=0u32)
triMesh(tree.bark,wood)
triMesh(tree.blades,leaf)
```

The seed controls trunk lean, branch directions, crown spacing, furrows, leaf roll and blade dimensions. The full model grows seven flared roots and ten scaffold limbs. Secondary shoots carry 6,250 compound leaves with four offset pairs and a terminal blade, totalling 56,250 folded leaflets. The tree is an artistic species model. Branches meet by overlapping sweeps and leaflets are thin surfaces, so it is unsuitable as a watertight printing mesh.

## Render and verify

From the CleverFX root, use a compatible compiler via `CLEVER_BIN`. The render expects the existing Metal runtime, Blender's AgX LUT, Open Image Denoise and FFmpeg.

```sh
examples/neem/test.sh
examples/neem/render.sh
```

The first command checks the scene, compares deterministic exports, varies the seed, validates each mesh, checks the packed coordinates and indices and rejects truncated data. The second renders a single 1536 × 1536 wavefront frame with 48 samples per pixel into `examples/neem/out/wave.png`. The meadow uses the same embedded bark and leaf assets for 38 more trees. The renderer shares those acceleration structures across instances.

## Runtime prototypes

```sh
examples/neem/export.sh "$PWD/examples/neem/out/neem-near.bin" near
examples/neem/export.sh "$PWD/examples/neem/out/neem-mid.bin" mid
examples/neem/export.sh "$PWD/examples/neem/out/neem-hero.bin" hero
```

The exporter defaults to seed 73. Optionally append a decimal u32 seed after the detail name. Near and mid share scaffold growth with the hero model and simplify individual leaf colonies into ring meshes. The default is near. Heights are measured above the ground origin. Scale each level independently to the target canopy radius and height.

| Level | Argument | Vertices | Triangles | Height, m | Radius, m |
| --- | --- | ---: | ---: | ---: | ---: |
| 0 | hero | 366,479 | 346,232 | 8.773 | 4.845 |
| 1 | near | 716 | 1,088 | 9.279 | 5.227 |
| 2 | mid | 226 | 328 | 9.157 | 5.171 |

The little-endian district format starts with u32 vertex and index counts. Each vertex stores ten f32 values for position XYZ, normal XYZ, linear RGB and material kind (9 foliage or 10 bark). Positions and normals rotate from CleverFX to the Y-up runtime as (x, z, −y). The final u32 triangle indices retain their winding. Runtime colors approximate the film materials. The binary omits the scene, lights, grass and distant instances.

Use `examples/neem/export.sh "$PWD/examples/neem/out/court.bin" court 128` for a more detailed street tree. Level 3 keeps the near scaffold and adds secondary twigs and six fans around every leaf cluster for 3,188 triangles.
