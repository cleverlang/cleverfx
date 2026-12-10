# CleverFX v3, Lane 7: CAD, constraints, canvas2d, live viewport

Branch `feat/cfx3-2d-viewport-cad`. Every claim below is marked as **verified** (a test or
a render I looked at) or **not verified**.

## How to re-run the checks

```
./cleverfx build
./cleverfx check                                    # every entry type-checks
clever c examples/cad_canvas2d_showcase/tests/src/main.clvr --exe -o out/cad-unit && ./out/cad-unit </dev/null
python3 tools/test_canvas2d.py                      # CPU reference + Metal parity + WGSL emitted
python3 tools/test_viewport.py                      # diff-writer round trips + server
./cleverfx render examples/cad_canvas2d_showcase --out out/cad_canvas2d_showcase.mp4 --frames 60 --spp 48 \
  --dump-frame 54 examples/cad_canvas2d_showcase/showcase_frame54.png
```

Results on 2026-12-10 (Apple GPU, Metal): `./cleverfx check` all 12 entries ok and each new
module ok when checked directly; CAD suite 68 ok, 0 failed; canvas2d suite all ok; viewport
suite 78 PASS, 0 failed; `tools/test_session.py` ALL PASS after the renderer change.

## 1. Procedural CAD (`src/modeling/cad.clvr`, `cad_convex.clvr`, `cad_scatter.clvr`)

| API | State |
| --- | --- |
| `csgUnion / csgDiff / csgIntersect / csgBoolean` | verified: closed output and volume identities on general, drilled, tilted, coplanar-flush, identical, cavity, disjoint, touching and chained cases |
| `bevel(mesh, radius, segments)` | verified on boxes, a hex prism and a tilted frustum: closed, bounds kept, volume within 0.06% of analytic |
| `voronoiFracture(mesh, seeds)` | verified: 14 convex shards sum to the source volume (7.99999998 of 8); 8 shards of a non-convex mesh sum to 6.7421395 of 6.7421395; every shard closed |
| `MeshParts.toCgeo` | verified for layout only (header, alignment, counts). Not loaded by the take runtime in a test |
| `scatterPoisson` | verified: 400 points, smallest gap 0.1802 for `minDist` 0.18; deterministic; slope and altitude filters hold |

Limits:
- CSG needs closed inputs. Coplanar or touching inputs are resolved by inflating B by a
  tiny epsilon (2e-6 of the scene size, doubling, at most 8 tries), so such results are
  exact to that epsilon, not to the bit. The hardest tested case needed 5 tries
  (epsilon 5.5e-5). If all tries fail, the result has `ok = false` and `csgDiff` returns A.
- `bevel` handles convex meshes only; a non-convex mesh comes back unchanged. Bevel a
  convex blank first, then cut it (the showcase does this).
- Non-convex fracture runs one `csgIntersect` per cell and is slow for many seeds.

## 2. Constraints (`src/modeling/constraints.clvr`)

`on`, `restOn`, `onMesh`, `flush`, `avoidOverlap`, `aimAt`, `frame`: all unit-tested.
- Contact: `restOn` puts the lowest vertices bit-exactly on the surface. `on` is exact
  (0.00000 in the scene IR) for geometry authored to five decimals; otherwise it can be one
  float step off. In the showcase, `./cleverfx ask ... contact` reports gap 0.0 for brass
  on plinth and crystal on plinth.
- The same query between the ground and the plinth reports 25 mm "penetration". That is
  an artefact of the query, not of the scene: `tools/ask.py` decides inside/outside of a
  mesh by ray parity, which is only valid for closed meshes, and the ground is an open
  sheet. The plinth's lowest z is 0.0 and the ground under it is 0.0 by construction.
- `avoidOverlap` moves boxes in XY only and keeps the first one fixed.
- `frame` fill is exact for the target's bounding box (tested at 0.25, 0.6, 0.9). The
  showcase shifts the framed camera sideways afterwards to make room for the card, so its
  final fill is not the requested 0.5.

## 3. canvas2d (`src/canvas2d`, `runtime/canvas2d.h`, `tools/canvas2d_bake`)

Verified:
- The kernel run as C: rect, circle, arc and line areas match analytic values; glyph ink
  area within 1.2% from 48 to 900 units; edges one pixel wide and the inner corner of L
  square at 22x atlas magnification; springs, keyframe tracks, groups, image layers.
- The same kernel as Metal inside `out/cleverfx-rt`: for a 93-item canvas at 1080p, 0 of
  8,294,400 layer bytes differ from the CPU result.
- Per-frame animation through the renderer: the showcase shades 60 frames, 123 items each.

Not verified / not done:
- **Vulkan itself was never run.** The WGSL that `clever wgsl` emits on every build was
  checked once by hand in Chrome's WebGPU (`tools/canvas2d_webgpu/index.html`): it compiles
  with two "unreachable code" warnings and no errors, and on the 93-item demo canvas 4 of
  8,294,400 layer bytes differ from the CPU result, each by 1/255. But that adapter was
  Apple Metal, so this proves the WGSL is valid and correct, not that it runs on a Vulkan
  driver. That check is manual, not part of `tools/test_canvas2d.py`, and nothing in the
  renderer consumes the WGSL.
- The CoreText overlay is still there. canvas2d runs beside it; nothing was removed.
- Video layers: the kernel and `image()` sample a BGRA layer and that is tested on the CPU,
  but the renderer never loads images or video frames into the layer block, so it drops
  `image` items. Not usable from a scene yet.
- Font: one built-in face, capitals, digits and ten symbols. No TTF loading.
- The session daemon and the viewport do not draw canvas2d (only `render`/`preview` do).
- The blend step reuses the Metal overlay pipeline; a Vulkan host would need its own.

## 4. Live viewport (`viewport/`, `./cleverfx viewport <scene>`)

Verified by `tools/test_viewport.py` (78 checks): diff-writer round trips, refusals, undo,
server endpoints. Driven by hand in Chrome on `examples/cleverfx_studio`: orbit, pick,
Z-gizmo drag, diff panel, refusal message, timeline scrub.

Not verified in the browser: pan, wheel zoom, "Save camera", the scene-camera checkbox and
the Undo button (their server paths are tested).

Limits: the session renders stills, so the timeline re-renders per scrub and applies only
`pos` from the stream (not rotation, scale, colour or overlays). Only the main `.clvr` is
scanned. Edits to objects made in loops, helpers or with computed positions are refused,
not guessed. Camera write-back changes `pos` and `target` only.

## 5. Showcase (`examples/cad_canvas2d_showcase`)

`showcase_frame54.png` is the 1080p frame I inspected: bevelled brass with two countersunk
holes and an angled slot, an exploded 9-shard crystal, 416 pebbles, the canvas card, chart
and gauge. The numbers on the card are computed in the scene (shard volumes, triangle
count, pebble count, share of solids passing the closed-mesh check, contact gap).
`out/showcase_frame09.png` (not committed) was also inspected for the mid-animation state.

Pebbles are sunk 6% into the ground at their scatter point, not solved with `restOn`.
The panel covers the near-left corner of the plinth. The two counters show "0" at full
opacity before their labels fade in.
