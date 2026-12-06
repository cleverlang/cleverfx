# CleverFX agent spec

Set `cleverfx = { path = "../.." }` in `[deps]`. Metres, Z-up, linear RGB, radians, lens mm.

```clvr
package shot
import std.*
import cleverfx.*
fun main(io: Io): U8 {
  val (sout, _, _, _, _, _, _, _) = io
  var out = sout
  runScene(out) {
    it.softbox(Softbox())
    val m = it.metal(Metal())
    it.sphere(Sphere(mat = m))
  }
}
```

`camera(Cam(pos,target,lens,fstop,focus,shiftX,shiftY,bokeh,roll))`, `sky(Sky(zenith,nadir))`, `bounces(Bounces(...))`. Use named fields and `v3`, `rgb`, `gray`, `hsv`.

Material methods return `Mat`. `plastic(Plastic(...)), metal(Metal(...)), glass(Glass(...)), water(Water(...)), clay(Clay(...)), emit(Emit(rad=...))`.

Geometry methods return `Obj`. `box(Box(c,half,mat)), rbox(RBox(c,half,r,mat)), sphere(Sphere(c,r,mat,lightRad)), cyl(Cyl(a,b,r,mat)), torus(Torus(c,axis,major,minor,mat)), softbox(Softbox(pos,aim,size,rad)), reededWall(ReededWall(...)), floor(z,half,mat)`. `hollowBox(HollowBox(c,half,r,wall,mat))` returns an outer/inner pair. Scope with `at(offset)`, `withMat(mat)`, `repeat(n)`. Presets include `threePointRig`, `darkStudioFloor`, `reededBackdrop`, `museumPedestal`.

`animate(frames,fps) { sc,f,t -> ... }` (seconds). `camera`, `exposure`, `set(obj,Pose(pos,rot,scale,col,em,rough))`, `setHollow`. Pose position offsets the pivot. Omitted fields persist.

`./cleverfx inspect|lint SCENE [--json] [--stream NDJSON] [--strict]`. `render|preview SCENE --out FILE.mp4 --frames N --spp N --fps N --grade film` supports `--wavefront`, `--dump-frame 0 FILE.png` and the `--strict` pixel oracle. Preview 720p/16 spp, render 1080p. SCENE accepts package, .clvr or .cfx.

Budget 65,568 GPU words including 2,080 reserved. Keep ≤16 sampled lights. `./cleverfx mcp` serves four tools.
