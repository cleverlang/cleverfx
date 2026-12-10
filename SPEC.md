# CleverFX agent spec

Set `cleverfx = { path = "../.." }` in `[deps]`. Metres, Z-up, linear RGB, radians, lens in mm.

```clvr
package shot
import std.*
import cleverfx.*
fun main(io: Io): U8 {
  val (sout, _, _, _, _, _, _, _) = io
  var out = sout
  runScene(out) {
    val c = v3(0.0f32, 0.0f32, 1.0f32)
    sunSky(SunSky(clouds = 0.35f32))
    darkStudioFloor()
    camera(Cam(pos = v3(0.0f32, -6.0f32, 2.0f32), target = c))
    val gold = metal(Metal(col = rgb(0.95f32, 0.78f32, 0.35f32), rough = 0.16f32))
    at(c) {
      triMesh(text3d("CLEVERFX", size = 0.6f32), gold)
    }
    var orbs = Buf<Obj>()
    withMat(gold) {
      repeat(6u32) { _ -> orbs.push(sphere(Sphere(r = 0.12f32))) }
    }
    animate(48u32, 24u32) { _, t ->
      for (k in 0u64 until orbs.len) {
        val a = k.toF32() * TAU / 6.0f32 + t
        set(orbs[k], Pose(pos = c + v3(a.cos() * 1.8f32, a.sin() * 1.8f32, 0.0f32)))
      }
    }
  }
}
```

Scene blocks take receiver lambdas: `runScene(out)`, `at(offset)` and `withMat(mat)` take `(&mut Scene).() -> Unit`, `repeat(n)` takes `(&mut Scene).(U32) -> Unit` (`{ i -> .. }`), and `animate(frames, fps)` takes `(&mut Scene).(U32, F32) -> Unit` (`{ f, t -> .. }`). The scene is `this`, so builder calls are unqualified. Write scene helpers as `fun Scene.name(&mut this, ..)` and call them the same way. A local or free function with the same name wins over a `Scene` method. Use `triMesh(text3d(..), mat)` or `this.text3d(..)`, and `this.sweep(..)`, to reach the `Scene` versions. Do not name locals after builder methods such as `floor` or `water`.


`Cam` fields include `pos,target,lens,fstop,focus,shiftX,shiftY,bokeh,roll,shutter`. Shutter in `[0,1]` samples the prior-to-current pose interval. `--motion-blur` sets 0.5 when unauthored. Use `sky(Sky(zenith,nadir))`, `sunSky(SunSky(sunDir,sunColor,sunRadius,turbidity,clouds,exposure))`, `hdri(Hdri(path,rot,strength))`, `haze(Haze(density,color,heightFalloff,sunScatter))`, or `bounces(Bounces(...))`.

Materials return `Mat`. Use `plastic`, `metal`, `glass`, `clay`, `emit`, and `water(Water(col,ior,absorb,rough,waveAmp,waveScale,flowSpeed))` with their named records. `Plastic`, `Metal`, and `Clay` support `pattern`, `patScale`, `patCol2`, `wetness`, `filmNm`, `filmIor` and `filmVar`. `Glass(col,rough,ior,absorb,abbe,filmNm,filmIor,filmVar)` adds spectral optics: `abbe` is the Abbe number V_d of a dispersive dielectric (about 20-30 flint, 55-65 crown, 0 off), which refracts each path at a hero wavelength with a Cauchy n(λ); `filmNm` coats it with an Airy thin film of index `filmIor` (default 1.38), and `filmVar` (0-1) varies the thickness in draining swirls. A soap bubble is `glass(Glass(ior = 1.0, filmNm = 430, filmIor = 1.33, filmVar = 0.7))`. Dispersive glass blocks shadow rays: the light it refracts arrives along path-traced caustic paths, so light it with `caustics` emitters such as `stripLight`. Patterns are `PAT_TILE`, `PAT_CONCRETE`, `PAT_WOOD`, `PAT_CHECKER`, and `PAT_STRIPE`.

`stripLight(StripLight(pos,aim,width,height,length,rad))` is a collimated beam: a narrow emitter at the back of a black channel that passes rays within about atan(width/length) of `aim`. `rectLight(c,u,v,rad,oneside,nocam,caustics)` is a raw rect emitter lit on its u×v side.

`overlay { ... }` composites native CoreText typography over the tonemapped frame before encoding. Items: `title`, `subtitle`, `label`, `badge` (rounded pill), `bar` (progress; `progress < 0` follows the shot) and `panel` (rounded plate). x and y are frame fractions with y up; sizes are pixels at 1080p. Timing keys `start`, `end`, `fadeIn`, `fadeOut`, `slide` and `typeOn` are seconds. A block outside `animate` applies to every frame; one inside applies to that frame (for example `bar(progress = t / 3.0)`). `--no-overlay` skips the layer.

`canvas2d { ... }` is the portable 2D layer (`src/canvas2d`): a display list shaded per pixel by the `canvasPass` kernel, which is CleverLang compiled to Metal (`out/build/cleverfx_canvas2d.metallib`, used by the renderer) and to WGSL (`out/build/canvas2d.wgsl`, emitted for Vulkan/WebGPU hosts). The artboard is 1920 x 1080 units at any output size, origin bottom-left, y up. Items: `rect`, `panel`, `circle`, `line`, `arc`, `triangle`, `image`, `text`, `kineticText`, `counter`, `barChart`, `lineChart`, `donut`, and `group(alpha, dx, dy) { }`. Text is drawn from a built-in MSDF atlas (capitals, digits and `- . ! / : % + , > #`; lowercase folds to capitals). Motion is a function of time: `spring(t, stiffness, damping)`, `springTo`, and `track(keys, t, ease)`. A block outside `animate` applies to every frame, one inside to that frame. `--no-overlay` skips it. `image` items are dropped by the renderer for now (no layer loading). `python3 tools/test_canvas2d.py` checks the kernel on the CPU and compares the Metal output with it.

Procedural CAD on `TriMesh` (`src/modeling/cad*.clvr`): `csgUnion`, `csgDiff`, `csgIntersect` (closed meshes in, closed mesh out; `csgBoolean` returns `CsgResult` with `ok`, `attempts`, `epsilon`, `why`), `boxMesh`, `cylinderMesh`, `meshVolume`, `bevel(mesh, radius, segments)` (convex meshes; others are returned unchanged), `voronoiFracture(mesh, seeds)` returning `MeshParts` (`part`, `mass`, `exploded`, `toCgeo`), `fractureSeeds`, and `scatterPoisson(surface, count, minDist, seed, ScatterFilter(minSlope, maxSlope, minAlt, maxAlt))`. Constraints (`src/modeling/constraints.clvr`): `on(child, surface)`, `restOn(mesh, surface)`, `onMesh`, `flush(child, wall, axis)`, `avoidOverlap(objects)`, `aimAt(pos, target)`, `frame(target, fillFraction, lens, direction)`. Details and limits: `src/modeling/DONE_V3_CREATIVE.md`.

`./cleverfx viewport <scene>` serves a browser viewport on the warm session: orbit, pan, zoom, click to pick, timeline, a translate gizmo, and source edits written back as minimal diffs (`viewport/`).

`foliage(Foliage(col,rough,ior,translucency,transTint,leafVar))` is a two-sided thin sheet for leaves. It combines a chlorophyll diffuse `col`, a waxy GGX cuticle (`rough` 0.24–0.35, `ior` 1.48), and diffuse transmission τ = `translucency` × `transTint` × `col`. `translucency` is the transmittance/reflectance ratio: real leaves sit around 0.8–1.0, and `transTint` absorbs blue for the yellow-green glow. τ is limited to 1 − `col` per channel, so the sheet never scatters more than it receives.

Lights behind a leaf illuminate it, with shadow rays leaving from the back face, and indirect rays pass through it. On meshes, `col` and `rough` multiply the texture and roughness, and `leafVar` in [0, 1] varies hue and value per connected component (one modelled leaf or spray) and adds about 2% dry leaves.

Geometry returns `Obj`. Use `box(Box(c,half,mat))`, `rbox(RBox(c,half,r,mat))`, `sphere(Sphere(c,r,mat,lightRad))`, `cyl(Cyl(a,b,r,mat))`, `torus(Torus(c,axis,major,minor,mat))`, `softbox(Softbox(pos,aim,size,rad))`, `floor`, `reededWall`, `hollowBox`, and `mesh(Mesh(path,pos,rot,scale,mat,smooth,tex,normalMap,roughMap,part))`. Mesh assets accept OBJ/GLB and PNG maps. `part` keeps only the GLB triangles whose material name contains it:

- `"!x"` keeps the other triangles.
- A leading `*` matches only the end of the name.

For example, `part = "*-leaf"` with `foliage` and `part = "!*-leaf"` with bark split one tree asset into two materials. An empty part warns and renders nothing. Relative assets resolve from the package or `.cfx` directory. `at`, `withMat`, and `repeat` scope construction.

`character(path,anim,audio,lipsync,pos,rot,scale,mat,start,speed,loop)` places a rigged glTF 2.0 `.glb` (skins with `JOINTS_0` u8/u16 and `WEIGHTS_0`, node hierarchy, morph targets with POSITION/NORMAL deltas, animation clips with translation, rotation (slerp), scale and weights channels; LINEAR, STEP or CUBICSPLINE). It is skinned on the GPU every frame (morphs, 4-bone linear blend, cofactor normals) and its BLAS is refit. `anim` names a clip (the first when null); `start` offsets it and `speed` scales it; it loops unless `loop = false`. `audio` is a speech WAV muxed into the video; `lipsync = true` drives ARKit-named blendshapes (`jawOpen`, `mouthFunnel`, `mouthPucker`, `mouthStretchLeft/Right`, `mouthSmileLeft/Right`, `eyeBlinkLeft/Right`, `browInnerUp`) and `head` pitch/yaw/roll from that audio (`tools/lipsync.py`), on top of the clip. In `.cfx` the settings ride on the mesh path: `mesh path "rig.glb?clip=idle_talk&audio=voice.wav&lipsync=1"`; `lipsync=FILE.json` takes precomputed curves. [Skinning](BENCH_SKINNING.md)

`triMesh(mesh,mat,pos,rot,scale)` registers a procedural mesh. Builders include `sweep(points,rolls,profile,closedProfile,closedPath,capEnds,guideUp)`, `loft` (`loftRings` / `loftSections`), `lathe`, `extrude`, `heightfield`, `metaballMesh`, `text3d`, and `loopSubdiv`. `Scene.sweep`, `Scene.metaballs`, and `Scene.text3d` register directly. Use `placeOn(child.bounds(),base.bounds())` and `alignTo` for placement. [Geometry signatures](BENCH_P1_MODELING.md)

`take(path,geometry,material,start,speed,upAxis,smooth,fallback,fallbackGeometry)` plays a clever-world CFXT0001 rigid-body take (48-byte BodyPose48 frames) with HW-RT: each body is a TLAS instance of a static BLAS, rebuilt from the mapped take every frame on the GPU. `geometry` is a CGEO0001 `.cgeo` (one BLAS per part, picked by each body's `mesh_id`) or `"domino_box"` / `"box"` (one shared BLAS scaled by `half_extents`). A body's packed `0xRRGGBBAA` colour multiplies `material`. `upAxis = "y"` reads clever-sim's +Y-up takes. Shutter blur uses the f-1 to f pose interval per instance. Benchmark with `render SCENE --bench-tlas N`. [Take playback](BENCH_TAKE_HWRT.md)

`animate(frames,fps) { f,t -> ... }` passes the frame index and time in seconds. Update with `camera`, `exposure`, `set(obj,Pose(pos,rot,scale,col,em,rough))` or `setHollow`. Positions offset the original pivot. Omitted fields persist.

`./cleverfx inspect|lint SCENE [--json] [--stream NDJSON] [--strict]` checks scene and primitive clearance without a GPU. `render|preview SCENE --out FILE.mp4 --frames N --spp N --fps N --grade film` supports `--wavefront`, repeatable `--dump-frame N FILE.png`, and the `--strict` pixel oracle. Preview is 720p/16 spp. Render defaults to 1080p. SCENE accepts a package, `.clvr`, or `.cfx`.

Budget 65,568 GPU words including 2,080 reserved, up to 16 sampled local lights. Mesh vertices and texturing live in separate GPU buffers. `./cleverfx mcp` serves `spec`, `inspect`, `preview`, and `render`.
