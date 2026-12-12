# Gulmohar in a sunlit court

The standalone demonstration uses a constructed courtyard to compare tree shapes and transmitted sunlight. The source geometry lives in `src/modeling/botany/gulmohar.clvr`. It has a flared root base, six asymmetric scaffold limbs, 24 secondary branches and 96 spreading foliage clusters. Its seed controls branch direction, height, leaf roll and flowering patches. The model interprets the species artistically.

```clvr
import cleverfx.*
import cleverfx.modeling.botany.*

val tree = gulmohar(seed=73u32, level=0u32, spread=1f32, flowering=0.68f32)
```

Use the resulting `bark`, `blades` and `bloom` meshes with separate materials. Spread scales the main limb reach. Flowering runs from zero to one and affects the probability that a shoot bears blossoms. The zero setting returns an empty bloom mesh. Omit that mesh from the scene when its triangle count is zero.

## Reproduce the frames

With the CleverFX Metal runtime built, set `CLEVER_BIN` and `OIDN_LIB` as needed. The AgX grade reads the local Blender LUT. Run these scripts from the CleverFX checkout.

```sh
examples/gulmohar/test.sh
examples/gulmohar/render.sh hero
examples/gulmohar/render.sh close
examples/gulmohar/render.sh near
```

The renders use an identical camera and lighting at 1536 × 1152 with 32 samples per pixel. See `examples/gulmohar/out/{hero,close,near}.png`. The tests verify deterministic output, alternate seeds, meshes with no flowers, triangle budgets, manifold components, normals, material kinds, Y-up coordinates and index offsets. Leaves and flowers are thin surfaces. Swept limbs intersect at their joints.

## Send a prototype to CleverEngine

```sh
examples/gulmohar/export.sh "$PWD/examples/gulmohar/out/court.bin" near 73
```

The optional decimal u32 seed defaults to 73. The export contains only the tree, rooted at zero. Measure its bounds for each seed before scaling to the site. The exporter uses the same little-endian district stream as neem. Two u32 counts for vertices and indices precede rows of ten f32 values (position XYZ, normal XYZ, linear RGB, kind) followed by u32 triangle indices. Kind 9 denotes leaves, 9.25 dense petals and 10 bark.

| Argument | Level | Seed 73 triangles | Height | Radius | Intended use |
| --- | ---: | ---: | ---: | ---: | --- |
| near | 1 | 10,395 | 9.39 m | 7.59 m | Courtyard groups, open pairs of tapered fins |
| close | 2 | 83,348 | 9.32 m | 7.26 m | Foreground, individual secondary leaf sprays |
| hero | 0 | 650,996 | 9.44 m | 7.30 m | Film, 230,400 leaflets and five-petal flowers |

The two lower-cost representations simplify the flowers and foliage. Runtime vertex colors approximate the layered materials in the standalone render. The geometry counts are independent of rendering hardware. Frame times depend on the renderer, camera, lighting, shadows and number of visible instances.
