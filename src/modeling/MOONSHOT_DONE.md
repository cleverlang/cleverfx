# Astra procedural modeling

Verified on 2026-12-22 in `feat/astra-moonshot`. The implementation reuses the CleverFX mesh, polygon, sweep, CAD and scattering APIs. Public entry points live in `cleverfx.modeling.*`.

## Geometry graph

Build a `Buf<GeoNode>` with `geoNode` and evaluate an output with `evaluateGeo(nodes, root)`. Inputs refer to earlier zero-based indices. Evaluation visits the dependencies of the requested output and leaves the graph and source meshes unchanged. Inspect the returned Result for invalid connections or a failed solid operation.

| Kind | Parameters |
| --- | --- |
| GEO_BOX | origin is the center and vector is the half size |
| GEO_CYLINDER | origin is the base, amount the radius, vector.z the height, count the segment count |
| GEO_MESH | source is a TriMesh |
| GEO_FIELD | field is an Sdf, origin and vector are lattice bounds, count is cells per axis |
| CURVE_SWEEP | path is a Vec3 polyline and profile a closed Vec2 section. Ends are capped |
| SCATTER | a is the surface, b the prototype. Count bounds the number of samples, amount is minimum spacing, seed controls repeatability |
| ALIGN_TO_NORMAL | a is a Scatter node. The prototype's local +Z follows the sampled normal |
| NOISE_DISPLACE | a supplies the mesh, amount scales displacement along angle-weighted normals, frequency and seed control value noise |
| BOOLEAN_CSG | a and b are closed solids. Mode selects CSG_UNION, CSG_DIFF or CSG_INTERSECT |
| SUBDIVIDE | count is the number of Catmull-Clark levels on the welded triangle cage |
| BEVEL | amount is the radius, count the segment count. Requires a convex solid |
| MIRROR | mode selects POLY_X, POLY_Y or POLY_Z |
| GEO_ARRAY | count includes the original and vector is the translation step |
| AUTO_UV | dominant-face box projection with amount metres per UV unit |

The host evaluates topology and sampling. The GPU `realizeInstances` pass expands positions and normals, with X over prototype vertices and Y over sites. The align flag selects the local frame. Use the prototype indices with the per-copy vertex offset. The output capacity is 4,194,304 vertices.

## Signed fields

`sdfSphere` and `sdfBox` give analytic signed distances, negative inside. Box half extents include the fillet. `combine` accepts the CSG operators and a smoothing radius. `shell` takes a half width. The gyroid is a scaled implicit field. Smooth blends and compound fields need not retain unit gradient.

`sdfMesh` evaluates a uniform lattice and contours the zero set with marching cubes. Include an exterior margin around the solid and use enough samples to resolve thin walls. Each crossing is shared by edge key. Adjacent cubes resolve checkerboard faces around the same negative corners. The output is a sampled approximation, and features thinner than a cell can disappear.

To use GPU sampling, dispatch `sampleField` in three dimensions for each postfix instruction. Set n to cells + 1, at most 256 on the GPU. Coordinates are X fastest. Kinds 0 through 6 are sphere, box, gyroid, shell, union, difference and intersection. Bind the preceding field for a unary operation or both operands for a binary operation. Use a fresh result grid and synchronize before reading it. Pass the final values and original expression to `contourField` for topology and gradient normals. CPU sampling supports up to 512 cells per axis.

## Surface and shard generators

`oceanSpectrum` builds seeded wind-directed Phillips modes. `oceanTile` also accepts hand-authored integer wave numbers. It evaluates deep-water dispersion at time t with an inverse radix-2 FFT over the three displacement channels. Supply a power-of-two resolution from 4 through 4096. The extra row and column duplicate the periodic boundary with UVs of one. Finite differences on wrapped displacements give normals and the horizontal Jacobian. The foam mask increases as the Jacobian falls below the threshold.

`fracture` accepts an outward-wound closed TriMesh, sites, positive density and UV scale. It merges near-duplicate seeds, clips Voronoi cells with the existing double-precision half-space solver, and intersects them with nonconvex solids. For cuts through coincident triangulation edges it first varies only the outer enclosure. The CAD fallback can perturb degenerate cuts. A failed topology check or relative volume error over 0.00002 returns an error. General floating-point cuts do not guarantee exact arithmetic.

Each shard contains a world-space render mesh, triangle interior mask, volume, mass, COM and diagonal inertia. Interior UVs use a planar basis. Validate with position welding because UV seams split render vertices. Pass a shard directly to `Xpbd.shard` in the physics package.

## Verification receipts

All 15 modeling files, including the existing botany sources, passed individual `$CLEVER_BIN check` invocations. The tests were built with `$CLEVER_BIN c src/modeling/tests.clvr --backend natir --exe -o <owned-output>`. Both native executions exited zero. Their complete reports compared equal with `cmp`.

| Check | Result |
| --- | --- |
| Single wave and seeded ocean | Analytic crest and horizontal displacement, animation, unit normals, foam and seams passed. 128-triangle OBJ FNV-1a 3171975744 |
| Box bisected at x = 0, repeated site | Exactly two closed shards, total volume 8, mass 24 at density 3, each Ixx 8. Nonzero interior UV triangle areas |
| Drilled box split obliquely | Two closed shards. Absolute mass residual below 0.000001 at density 2 after varying enclosure padding |
| Field topology | Rounded smooth union and cut, shell and bounded gyroid passed indexed watertightness checks |
| Graph | Scatter, alignment, mirror, array, subdivision, displacement and UV chain produced 2,304 watertight triangles after position welding. OBJ FNV-1a 3517146362 |
| Solid operations | Cylinder subtraction, convex bevel and capped square sweep passed. Sweep volume exactly 8 |

The GPU modules compiled with `$CLEVER_BIN metal <file> --msl` streamed into `xcrun -sdk macosx metal -O3 -c -x metal - -o <air>` and with `$CLEVER_BIN spirv <file> -o <spv>`. Metal and SPIR-V reflection agreed on the entry names.

| Module | Entry | AIR bytes | SPIR-V bytes |
| --- | --- | ---: | ---: |
| nodes.clvr | realizeInstances | 4,848 | 3,740 |
| sdf.clvr | sampleField | 6,336 | 6,412 |

Apple's linker accepted both modules together with the physics modules. GPU execution and timing were not measured. See [the physics receipt](../physics/DONE.md) for compiler details and the combined verification scope.
