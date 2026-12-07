# CleverFX procedural modeling

Import `cleverfx.*` to use the pure CleverLang geometry modules. They use the same Z-up convention as `Scene`. The mesh writers produce triangular Wavefront OBJ with positions, texture coordinates, normals, and one-based `v/vt/vn` face references.

## Indexed geometry

`TriMesh()` creates an empty mesh. Its structure-of-arrays fields are `vx, vy, vz, nx, ny, nz, u, v: Buf<F32>` and `ia, ib, ic: Buf<U32>`. Mesh indices are zero-based and triangles use counterclockwise winding as seen from the outward side.

| TriMesh method | Behavior |
| --- | --- |
| `vertexCount(): U64`, `triangleCount(): U64` | Count positions and triangles. |
| `position(i: U64): Vec3`, `normal(i: U64): Vec3` | Read vertex attributes. |
| `addVertex(p: Vec3, u: F32 = 0, v: F32 = 0): U32` | Append a vertex with a +Z default normal and return its index. |
| `setNormal(i: U64, n: Vec3)`, `addTriangle(a: U32, b: U32, c: U32)` | Edit a normal or append an indexed triangle. |
| `recomputeSmoothNormals()` | Accumulate unnormalized face crosses in F64 and normalize each vertex sum. |
| `recomputeFlatNormals()` | Split vertices per triangle for crisp normals and preserve their UVs. |
| `translate(offset: Vec3)`, `scale(factors: Vec3)`, `rotateEuler(angles: Vec3)` | Transform in place. Scale uses inverse-transpose normals and adjusts winding for reflections. Euler angles are in radians and apply X, Y, then Z. |
| `merge(other: &TriMesh)`, `bounds(): Aabb` | Append another mesh with rebased indices, or compute min/max bounds. Empty bounds are both zero. |
| `validate(weldPositions: Bool = false): MeshValidation` | Check buffer lengths, finite attributes, unit normals, index range, triangle area, duplicates, edge incidence, winding, isolated vertices, and disconnected vertex fans. Optional exact-position welding checks geometric seams after flat normal generation. |
| `toObj(): Buf<U8>`, `writeObj(fs: &mut Fs, path: String): Bool` | Serialize using round-trip float text. `writeObj` stages the file beside the destination and atomically replaces it on success. Paths are relative to the supplied filesystem capability. |

A valid manifold can have boundary edges. `MeshValidation.watertight` requires a valid mesh with zero boundary edges. Multiple separate closed shells can share a mesh. Validation covers indexed topology and local geometry. Profile and path choices determine geometric self-intersection.

## Surface builders

`Vec2(x: F32 = 0, y: F32 = 0)` and `v2(x: F32, y: F32): Vec2` provide 2D coordinates. Builders return an empty mesh for rejected inputs such as invalid dimensions, buffer counts, or polygons.

| Function | Behavior |
| --- | --- |
| `profileCircle(r: F32, segs: U32): Buf<Vec2>` | CCW circular profile with one vertex per angular sample. |
| `profileFlumeU(radius: F32, wallHeight: F32, thick: F32, segs: U32): Buf<Vec2>` | U-shaped channel with its opening along positive profile Y. Positive thickness gives a closed wall cross-section. Zero thickness gives the open wetted surface. |
| `profileRoundedRect(w: F32, h: F32, r: F32, segs: U32): Buf<Vec2>` | Centered rectangle with `segs` subdivisions per rounded corner. Radius is limited by the smaller half-size. |
| `profileRing(rOuter: F32, rInner: F32, segs: U32): RingProfile` | Concentric, corresponding `outer` and `inner` loops for a hollow sweep. |
| `sweep(pts: &Buf<Vec3>, rolls: &Buf<F32>, profile: &Buf<Vec2>, closedProfile: Bool, closedPath: Bool, capEnds: Bool = false, guideUp: Vec3? = null): TriMesh` | Sweep sampled stations with rotation-minimizing frames by default. A `guideUp` projects a preferred vertical into the section plane before applying bank. Rolls are a right-hand rotation in radians about the path tangent. Pass an empty roll buffer for zero bank or one roll per input point. Closed paths share vertices around the join. End caps apply to a closed profile on an open path. |
| `sweepRing(pts: &Buf<Vec3>, rolls: &Buf<F32>, profile: &RingProfile, closedPath: Bool, capEnds: Bool = true): TriMesh` | Sweep both annular walls. On open paths, end caps form rims while leaving the bore open. |
| `loftRings(rings: &Buf<Vec3>, ringCount: U32, segs: U32, capEnds: Bool, closedProfile: Bool = true): TriMesh` | Join corresponding samples in a flat ring-major buffer. Supply closed rings CCW as viewed from the next station. End caps support simple planar concave profiles. |
| `loft(rings: &Buf<Vec3>, ringCount: U32, segs: U32, capEnds: Bool = false): TriMesh` | Loft corresponding closed section profiles. |
| `loftSections(rings: &Buf<Vec3>, ringCount: U32, segs: U32, closed: &Buf<Bool>, capEnds: Bool = false): TriMesh` | Loft between open and closed sections. A span between two closed stations joins the first and last profile samples. Caps apply to closed end sections. |
| `lathe(profile: &Buf<Vec2>, segs: U32): TriMesh` | Revolve `(radius, Z)` around Z. Zero-radius ends form single indexed poles. Repeat the first sample to close a meridian with two positive-radius ends. |
| `extrude(poly2d: &Buf<Vec2>, depth: F32, bevel: F32 = 0, bevelSegs: U32 = 3): TriMesh` | Extrude a simple polygon in XY from Z = 0 to `depth`. Ear clipping supports concave caps. The rounded bevel shrinks to fit depth and contour geometry. |
| `extrudeContours(points: &Buf<Vec2>, ends: &Buf<U32>, depth: F32, bevel: F32 = 0, bevelSegs: U32 = 3): TriMesh` | Extrude an outer contour with holes. Supply contiguous vertices for each loop and its exclusive end index in `ends`. Loops may use either winding. |
| `heightfield(nx: U32, nz: U32, sizeX: F32, sizeY: F32, fn: (F32, F32) -> F32): TriMesh` | Sample an `nx × nz` XY grid centered at the origin, with Z from `fn(x, y)`. Normals are area-weighted and UVs span `[0, 1]²`. |
| `loopSubdiv(mesh: &TriMesh, iters: U32): TriMesh` | Apply Loop edge and vertex weights to a manifold triangle mesh, including the open boundary rules. Each pass quadruples the triangle count. |

Sweep, loft, and lathe use shared geometry and normals at closed seams. Their single UV pair per vertex gives closed wraps a UV interpolation seam. Extrusion, heightfield, and metaballs use planar UVs.

## Metaballs and text

- `Metaball(c: Vec3, r: F32, weight: F32 = 1.0f32)` defines a compact field with support out to `2r`. One unit-weight ball crosses the default isovalue at radius `r`.
- `metaballMesh(balls: &Buf<Metaball>, boundsMin: Vec3, boundsMax: Vec3, resX: U32, resY: U32, resZ: U32, iso: F32 = 1.0f32): TriMesh` extracts a level surface from a grid of the given cell counts. Conforming tetrahedra share crossing vertices and analytical field gradients provide outward normals. The mesh closes when the sampled level surface is enclosed by the bounds. A surface crossing the bounds has an open boundary. Separate particle clusters can produce separate shells.
- `text3d(text: String, size: F32 = 1.0f32, depth: F32 = 0.2f32, bevel: F32 = 0.03f32): TriMesh` extrudes original geometric outlines in XY with baseline Y = 0 and depth along +Z. It supports A–Z, 0–9, `-`, `.`, `!`, and `/`, and folds lowercase ASCII to uppercase. Spaces, tabs, and newlines position glyphs. The cap height is `size`.

## Spatial assembly

- `Aabb(min: Vec3, max: Vec3)` has `center(): Vec3`, `size(): Vec3`, and `translated(offset: Vec3): Aabb`.
- `placeOn(child: Aabb, base: Aabb, gap: F32 = 0): Vec3` and `child.placeOn(base, gap)` give the offset to center the child in XY and place its lower Z at the base's upper Z plus gap.
- `alignTo(child: Aabb, target: Aabb, ax: U8, mode: U8): Vec3` and `child.alignTo(target, ax, mode)` return a one-axis offset. Axes `AXIS_X/Y/Z` are 0/1/2 and modes `ALIGN_MIN/CENTER/MAX` are 0/1/2.
- `aabbClearance(a: Aabb, b: Aabb): F32` and `a.clearance(b)` return Euclidean separation when disjoint, zero at contact, or the negative minimum translation distance when penetrating.
- `Scene.placeOn(child: Aabb, base: Aabb, body: (&mut Scene).() -> Unit, gap: F32 = 0)` and `Scene.alignTo(child: Aabb, target: Aabb, ax: U8, mode: U8, body: (&mut Scene).() -> Unit)` apply the computed offset inside a scoped `Scene.at` block.
- `splineEvalCatmullRom(ctrl: &Buf<Vec3>, u: F32): Vec3` evaluates a clamped uniform Catmull–Rom spline. Each integer `u` selects one control station. `splineTangent(ctrl: &Buf<Vec3>, u: F32): Vec3` returns the normalized derivative, or zero at a stationary point. `splineBankRoll(ctrl: &Buf<Vec3>, u: F32, strength: F32 = 1.0f32, maxRoll: F32 = 0.65f32): F32` maps horizontal curvature to a clamped roll in radians that lowers the inside edge of a turn.

## Native benchmarks

Apple M5 Max, macOS 27.3. Times are the median of five native runs after one warm-up run. The compiled CleverLang executable measures elapsed monotonic time for each builder, including procedural input generation and normals. Validation, serialization, and file I/O run after the timer stops.

| Mesh | Vertices | Triangles | Boundary edges | Components | Generation (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Flume | 10,478 | 20,952 | 0 | 1 | 0.359 |
| Ceramic vase | 9,970 | 19,936 | 0 | 1 | 0.291 |
| Wave | 14,065 | 27,648 | 480 | 1 | 0.871 |
| 119-particle splash | 24,946 | 49,888 | 0 | 1 | 6.985 |
| CLEVERFX logo | 760 | 1,492 | 0 | 8 | 0.097 |
| Loop sculpture | 9,730 | 19,456 | 0 | 1 | 0.558 |

### Reproduce

Run from the repository root.

```sh
export CLEVER_BIN=/Users/betterclever/projects/clever/worktrees/gpu-reg-lean/.lake/build/bin/clever
mkdir -p out
./cleverfx check
"$CLEVER_BIN" c examples/geo_selftest/tests/src/main.clvr --exe -o out/geo-unit
./out/geo-unit
"$CLEVER_BIN" c examples/geo_selftest/src/main.clvr --exe -o out/geo-selftest
./out/geo-selftest
python3 examples/geo_selftest/verify.py
```

The generator defaults to `out/geo_selftest`. An optional argument selects a different path relative to the current working directory. The verifier loads every OBJ, validates the expected topology, prints bounds and counts, and compiles a temporary C harness for the repository's `runtime/mesh_loader.h`.
