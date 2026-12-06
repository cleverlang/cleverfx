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
    val c = v3(0.0f32, 0.0f32, 1.2f32)
    it.camera(Cam(pos = v3(0.0f32, -5.0f32, 2.2f32), target = c))
    it.threePointRig(c)
    it.sphere(Sphere(c = c, mat = it.metal(Metal())))
  }
}
```

`Cam` fields include `pos,target,lens,fstop,focus,shiftX,shiftY,bokeh,roll,shutter`. Shutter in `[0,1]` samples the prior-to-current pose interval. `--motion-blur` sets 0.5 when unauthored. Use `sky(Sky(zenith,nadir))`, `sunSky(SunSky(sunDir,sunColor,sunRadius,turbidity,clouds,exposure))`, `hdri(Hdri(path,rot,strength))`, `haze(Haze(density,color,heightFalloff,sunScatter))`, or `bounces(Bounces(...))`.

Materials return `Mat`. Use `plastic`, `metal`, `glass`, `clay`, `emit`, and `water(Water(col,ior,absorb,rough,waveAmp,waveScale,flowSpeed))` with their named records. `Plastic`, `Metal`, and `Clay` support `pattern`, `patScale`, `patCol2`, `wetness`, and `filmNm`. Patterns are `PAT_TILE`, `PAT_CONCRETE`, `PAT_WOOD`, `PAT_CHECKER`, and `PAT_STRIPE`.

Geometry returns `Obj`. Use `box(Box(c,half,mat))`, `rbox(RBox(c,half,r,mat))`, `sphere(Sphere(c,r,mat,lightRad))`, `cyl(Cyl(a,b,r,mat))`, `torus(Torus(c,axis,major,minor,mat))`, `softbox(Softbox(pos,aim,size,rad))`, `floor`, `reededWall`, `hollowBox`, and `mesh(Mesh(path,pos,rot,scale,mat,smooth,tex,normalMap,roughMap))`. Mesh assets accept OBJ/GLB and PNG maps. Relative assets resolve from the package or `.cfx` directory. `at`, `withMat`, and `repeat` scope construction.

`triMesh(mesh,mat,pos,rot,scale)` registers a procedural mesh. Builders include `sweep(points,rolls,profile,closedProfile,closedPath,capEnds,guideUp)`, `loft` (`loftRings` / `loftSections`), `lathe`, `extrude`, `heightfield`, `metaballMesh`, `text3d`, and `loopSubdiv`. `Scene.sweep`, `Scene.metaballs`, and `Scene.text3d` register directly. Use `placeOn(child.bounds(),base.bounds())` and `alignTo` for placement. [Geometry signatures](BENCH_P1_MODELING.md)

`animate(frames,fps) { sc,f,t -> ... }` uses seconds. Update with `camera`, `exposure`, `set(obj,Pose(pos,rot,scale,col,em,rough))` or `setHollow`. Positions offset the original pivot. Omitted fields persist.

`./cleverfx inspect|lint SCENE [--json] [--stream NDJSON] [--strict]` checks scene and primitive clearance without a GPU. `render|preview SCENE --out FILE.mp4 --frames N --spp N --fps N --grade film` supports `--wavefront`, repeatable `--dump-frame N FILE.png`, and the `--strict` pixel oracle. Preview is 720p/16 spp. Render defaults to 1080p. SCENE accepts a package, `.clvr`, or `.cfx`.

Budget 65,568 GPU words including 2,080 reserved, up to 16 sampled local lights. Mesh vertices and texturing live in separate GPU buffers. `./cleverfx mcp` serves `spec`, `inspect`, `preview`, and `render`.
