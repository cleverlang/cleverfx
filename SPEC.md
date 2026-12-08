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

Materials return `Mat`. Use `plastic`, `metal`, `glass`, `clay`, `emit`, and `water(Water(col,ior,absorb,rough,waveAmp,waveScale,flowSpeed))` with their named records. `Plastic`, `Metal`, and `Clay` support `pattern`, `patScale`, `patCol2`, `wetness`, and `filmNm`. Patterns are `PAT_TILE`, `PAT_CONCRETE`, `PAT_WOOD`, `PAT_CHECKER`, and `PAT_STRIPE`.

Geometry returns `Obj`. Use `box(Box(c,half,mat))`, `rbox(RBox(c,half,r,mat))`, `sphere(Sphere(c,r,mat,lightRad))`, `cyl(Cyl(a,b,r,mat))`, `torus(Torus(c,axis,major,minor,mat))`, `softbox(Softbox(pos,aim,size,rad))`, `floor`, `reededWall`, `hollowBox`, and `mesh(Mesh(path,pos,rot,scale,mat,smooth,tex,normalMap,roughMap))`. Mesh assets accept OBJ/GLB and PNG maps. Relative assets resolve from the package or `.cfx` directory. `at`, `withMat`, and `repeat` scope construction.

`character(path,anim,audio,lipsync,pos,rot,scale,mat,start,speed,loop)` places a rigged glTF 2.0 `.glb` (skins with `JOINTS_0` u8/u16 and `WEIGHTS_0`, node hierarchy, morph targets with POSITION/NORMAL deltas, animation clips with translation, rotation (slerp), scale and weights channels; LINEAR, STEP or CUBICSPLINE). It is skinned on the GPU every frame (morphs, 4-bone linear blend, cofactor normals) and its BLAS is refit. `anim` names a clip (the first when null); `start` offsets it and `speed` scales it; it loops unless `loop = false`. `audio` is a speech WAV muxed into the video; `lipsync = true` drives ARKit-named blendshapes (`jawOpen`, `mouthFunnel`, `mouthPucker`, `mouthStretchLeft/Right`, `mouthSmileLeft/Right`, `eyeBlinkLeft/Right`, `browInnerUp`) and `head` pitch/yaw/roll from that audio (`tools/lipsync.py`), on top of the clip. In `.cfx` the settings ride on the mesh path: `mesh path "rig.glb?clip=idle_talk&audio=voice.wav&lipsync=1"`; `lipsync=FILE.json` takes precomputed curves. [Skinning](BENCH_SKINNING.md)

`triMesh(mesh,mat,pos,rot,scale)` registers a procedural mesh. Builders include `sweep(points,rolls,profile,closedProfile,closedPath,capEnds,guideUp)`, `loft` (`loftRings` / `loftSections`), `lathe`, `extrude`, `heightfield`, `metaballMesh`, `text3d`, and `loopSubdiv`. `Scene.sweep`, `Scene.metaballs`, and `Scene.text3d` register directly. Use `placeOn(child.bounds(),base.bounds())` and `alignTo` for placement. [Geometry signatures](BENCH_P1_MODELING.md)

`animate(frames,fps) { f,t -> ... }` passes the frame index and time in seconds. Update with `camera`, `exposure`, `set(obj,Pose(pos,rot,scale,col,em,rough))` or `setHollow`. Positions offset the original pivot. Omitted fields persist.

`./cleverfx inspect|lint SCENE [--json] [--stream NDJSON] [--strict]` checks scene and primitive clearance without a GPU. `render|preview SCENE --out FILE.mp4 --frames N --spp N --fps N --grade film` supports `--wavefront`, repeatable `--dump-frame N FILE.png`, and the `--strict` pixel oracle. Preview is 720p/16 spp. Render defaults to 1080p. SCENE accepts a package, `.clvr`, or `.cfx`.

Budget 65,568 GPU words including 2,080 reserved, up to 16 sampled local lights. Mesh vertices and texturing live in separate GPU buffers. `./cleverfx mcp` serves `spec`, `inspect`, `preview`, and `render`.
